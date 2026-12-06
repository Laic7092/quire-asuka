// The book engine's C ABI, shaped for Asuka.
//
// ebook-engine 0.13.0's scalar surface takes an opaque `EbEngine *` and, for
// layout, a `const EbLayoutOptions *`; a selection is an `EbSelection *` whose
// rectangles and text only the library can read. Asuka's `extern` passes
// structs by value and can't read memory behind a `Pointer`, so this file is
// the thin adapter:
//
//   * the layout options (size/version + viewport + style) are built here from
//     scalars, so engine.asuka keeps its flat `layout(...)` call;
//   * a selection's parts come back one at a time from its snapshot pointer;
//   * full-text search (`Request::Search`) is on the postcard face only, so
//     the request's few bytes are written here and the answer is kept as a
//     handle whose hits come back one field at a time (see `quire_search`);
//   * so is the body font size (`Request::BaseFontSize`), which turns the
//     reader's point size into the engine's scale (see `quire_base_font_size`);
//   * `quire_cstr` turns a `const char *` field of a by-value struct back into
//     a string (the pointer stays the library's, valid until the book closes);
//   * both release functions have the signature Asuka's `extern type` wants
//     (one pointer, no result).
//
// `ebook_abi.h` beside this file is the 0.13.0 header (ABI 6): the library for
// the host is in `lib/<target>/`, and both are the same release. From 0.13.0 a
// chapter has one layout — a chapter-local content flow plus page breakpoints
// — so the old `flow_*` names are `view_*` here, and `EbPageInfo` carries the
// page's `start` in that flow. A library built for another ABI is a build
// mistake, and the app's startup check says so.

#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "ebook_abi.h"

// 一次问完读者在哪：章、章内比例、全书比例。布局与 `ebook_abi.h` 里的
// `EbLoc` 同一种形状（标量按值），Asuka 能直接读。
typedef struct {
    int32_t spine; /* -1：这个 y 不在正文里 */
    float within;  /* 0..1，这一章 */
    float percent; /* 0..1，全书 */
    float total;   /* 全书流坐标的总长，也就是滚动容器的 contentSize */
} QuirePlace;

// One chapter as the column shows it: where it starts and how tall it is.
typedef struct {
    int32_t ok;
    uint32_t spine;
    float top;
    float height;
} QuireFlowChapter;

// Where a point in the column falls in the text.
typedef struct {
    int32_t spine; /* -1：这里没有字 */
    uint32_t line;
    uint32_t byte;
    float y;       /* 行盒顶边，全书流坐标 */
} QuireFlowHit;

// The engine handle is a `Mutex<Engine>` inside: any thread may call it, and
// calls queue there rather than race. Asuka's `spawn` still won't take an
// extern type across threads, so a band is drawn through a lease: a pointer
// an Asuka int can carry, with one more reference behind it. The lease lives
// in this table until the C call that draws the band gives it back.
//
// An entry starts at two references: the caller's handle and the lease. The
// handle's own release is the same `quire_engine_free`; whichever side lets
// go last closes the book.
typedef struct {
    EbEngine *engine;
    unsigned refs;
} EngineLease;

static EngineLease *engine_leases;
static size_t engine_lease_count;
static size_t engine_lease_cap;
static atomic_flag engine_lease_lock = ATOMIC_FLAG_INIT;

static void lease_lock(void) {
    while (atomic_flag_test_and_set_explicit(&engine_lease_lock, memory_order_acquire)) {
    }
}

static void lease_unlock(void) {
    atomic_flag_clear_explicit(&engine_lease_lock, memory_order_release);
}

// Adds a lease on engine. False when the table couldn't grow.
static bool lease_hold(EbEngine *engine) {
    bool ok = true;
    lease_lock();
    for (size_t i = 0; i < engine_lease_count; i++) {
        if (engine_leases[i].engine == engine) {
            engine_leases[i].refs++;
            goto out;
        }
    }
    if (engine_lease_count == engine_lease_cap) {
        size_t cap = engine_lease_cap == 0 ? 8 : engine_lease_cap * 2;
        EngineLease *grown = realloc(engine_leases, cap * sizeof *grown);
        if (grown == NULL) {
            ok = false;
            goto out;
        }
        engine_leases = grown;
        engine_lease_cap = cap;
    }
    engine_leases[engine_lease_count].engine = engine;
    engine_leases[engine_lease_count].refs = 2;  // the handle, and this lease
    engine_lease_count++;
out:
    lease_unlock();
    return ok;
}

// Drops one reference; true when there was no lease left and the book is the
// last one to close.
static bool lease_drop(EbEngine *engine) {
    bool last = true;
    lease_lock();
    for (size_t i = 0; i < engine_lease_count; i++) {
        if (engine_leases[i].engine != engine) {
            continue;
        }
        if (engine_leases[i].refs > 1) {
            engine_leases[i].refs--;
            last = false;
        } else {
            engine_leases[i] = engine_leases[--engine_lease_count];
        }
        break;
    }
    lease_unlock();
    return last;
}

void quire_engine_free(EbEngine *engine) {
    if (engine != NULL && lease_drop(engine)) {
        eb_plain_close(engine);
    }
}

// A lease on engine as the integer `spawn` can carry; 0 when none.
uint64_t quire_engine_lease(EbEngine *engine) {
    if (engine == NULL || !lease_hold(engine)) {
        return 0;
    }
    return (uint64_t)(uintptr_t)engine;
}

// ---- 全书坐标 ⇄ (章, 章内坐标) ----
//
// The engine's view session is in chapter-local coordinates: a place is a
// chapter and a distance into it. The Scroll is one column, so the host keeps
// the chapter tops — a prefix sum of the heights the engine reports, which are
// estimates until a chapter has been laid out. A top moves when a chapter above
// it is measured; that re-lays-out the views, it never re-renders a band.
//
// The table is written from the thread that drew a band (a `spawn`) and read by
// the reader's own frames, so it has a lock of its own. Nothing under that lock
// calls the engine: a band being painted holds the engine's lock for as long as
// its pictures take, and the reader must not wait behind it here.
#define QUIRE_FLOW_MAX 8192

static EbEngine *flow_engine;
static uint32_t flow_count;
static float flow_tops[QUIRE_FLOW_MAX];
static float flow_heights[QUIRE_FLOW_MAX];
static atomic_flag flow_lock = ATOMIC_FLAG_INIT;

static void flow_lock_take(void) {
    while (atomic_flag_test_and_set_explicit(&flow_lock, memory_order_acquire)) {
    }
}

static void flow_lock_drop(void) {
    atomic_flag_clear_explicit(&flow_lock, memory_order_release);
}

// Tops from `at` on, from the heights. Caller holds the lock.
static void flow_tops_from(uint32_t at) {
    if (at == 0) {
        flow_tops[0] = 0.0f;
        at = 1;
    }
    for (uint32_t i = at; i < flow_count; i++) {
        flow_tops[i] = flow_tops[i - 1] + flow_heights[i - 1];
    }
}

// The chapter a book y falls in; -1 when the table is empty. Caller holds the lock.
static int32_t flow_spine_at(float y) {
    if (flow_count == 0) {
        return -1;
    }
    uint32_t lo = 0;
    uint32_t hi = flow_count;
    while (lo + 1 < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (flow_tops[mid] <= y) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return (int32_t)lo;
}

// A book y as the engine's place. Caller holds the lock.
static EbViewPos flow_pos_at(float y) {
    EbViewPos pos = {0, 0.0f};
    int32_t spine = flow_spine_at(y);
    if (spine < 0) {
        return pos;
    }
    float local = y - flow_tops[spine];
    pos.spine = (uint32_t)spine;
    pos.y = local < 0.0f ? 0.0f : local;
    return pos;
}

// The column's height. Caller holds the lock.
static float flow_total(void) {
    if (flow_count == 0) {
        return 0.0f;
    }
    return flow_tops[flow_count - 1] + flow_heights[flow_count - 1];
}

// Asking the engine for one chapter's height costs its lock, so it happens
// outside ours.
static float flow_chapter_height(EbEngine *engine, uint32_t spine) {
    EbViewChapter chapter = eb_plain_view_estimate(engine, spine);
    return chapter.ok ? chapter.height : 0.0f;
}

static void flow_store_height(uint32_t spine, float height) {
    flow_lock_take();
    if (spine < flow_count && flow_heights[spine] != height) {
        flow_heights[spine] = height;
        flow_tops_from(spine + 1);
    }
    flow_lock_drop();
}

static void flow_table_build(EbEngine *engine);

// A streamed book gains chapters while it is open: the table is rebuilt when
// the count stopped matching. One call to the engine, no layout.
static void flow_table_ensure(EbEngine *engine) {
    if (engine != flow_engine || eb_plain_view_chapter_count(engine) != flow_count) {
        flow_table_build(engine);
    }
}

// One entry per chapter, from the engine's estimates: an open book costs a call
// per chapter, not a layout per chapter.
static void flow_table_build(EbEngine *engine) {
    uint32_t count = eb_plain_view_chapter_count(engine);
    if (count > QUIRE_FLOW_MAX) {
        count = QUIRE_FLOW_MAX;
    }
    static float heights[QUIRE_FLOW_MAX];
    for (uint32_t i = 0; i < count; i++) {
        heights[i] = flow_chapter_height(engine, i);
    }
    flow_lock_take();
    flow_engine = engine;
    flow_count = count;
    for (uint32_t i = 0; i < count; i++) {
        flow_heights[i] = heights[i];
    }
    flow_tops_from(0);
    flow_lock_drop();
}

// Draws one band on the thread that took the lease, and gives the lease back
// even when the band fails. A cancelled `spawn` still runs to its end, so the
// lease can't outlive the work.
int32_t quire_flow_band_lease(uint64_t address, float y, float height,
                              float scale, uint32_t ink, uint32_t paper,
                              bool bold, bool skip_images, const char *path) {
    EbEngine *engine = (EbEngine *)(uintptr_t)address;
    int32_t rc = -1;
    if (engine != NULL && height > 0) {
        flow_table_ensure(engine);
        flow_lock_take();
        EbViewPos pos = flow_pos_at(y);
        uint32_t last = flow_pos_at(y + height).spine;
        flow_lock_drop();

        EbViewTileOptions options;
        memset(&options, 0, sizeof(options));
        options.size = (uint32_t)sizeof(options);
        options.version = EB_VIEW_TILE_OPTIONS_VERSION;
        options.pos = pos;
        options.height = height;
        options.scale = scale;
        options.ink = ink;
        options.paper = paper;
        options.bold = bold;
        options.skip_images = skip_images;
        rc = eb_plain_view_tile(engine, &options, path);

        // 这一块碰到的章排出来了：它们的高度不再是估计值。宽度最多两章。
        if (rc == 0) {
            for (uint32_t i = pos.spine; i <= last; i++) {
                flow_store_height(i, flow_chapter_height(engine, i));
            }
        }
    }
    quire_engine_free(engine);
    return rc;
}

// 画面换代：正在画的那一块在解下一张图之前停下。不取引擎锁 —— 它的意义正
// 是要在锁被别人握着的时候把它松开，所以这一问永远立刻返回，主线程可以每
// 开始画一块就问一次。
void quire_flow_cancel(EbEngine *engine) {
    eb_plain_view_cancel(engine);
}

// 一个流坐标落在哪一章、章内几分之几、全书几分之几，一次问完。
//
// 这三问在引擎的那把锁后面，而画一块带子整段时间都握着那把锁：宿主在滚动
// 的每一帧里问它，就是在等一次图片解码。所以它们也走 lease —— 问的人站在
// 另一个线程上等，滚动的这一帧不站。
QuirePlace quire_flow_place_lease(uint64_t address, float y) {
    QuirePlace place = {-1, 0.0f, 0.0f, 0.0f};
    EbEngine *engine = (EbEngine *)(uintptr_t)address;
    if (engine != NULL) {
        flow_table_ensure(engine);
        flow_lock_take();
        int32_t spine = flow_spine_at(y);
        float top = spine >= 0 ? flow_tops[spine] : 0.0f;
        flow_lock_drop();
        if (spine >= 0) {
            // 这一章可能还是估计值：量它（只量它），章内比例才说得准。
            uint32_t index = (uint32_t)spine;
            float height = flow_chapter_height(engine, index);
            flow_store_height(index, height);
            place.spine = spine;
            if (height > 0.0f) {
                float local = y - top;
                if (local < 0.0f) {
                    local = 0.0f;
                }
                if (local > height) {
                    local = height;
                }
                place.within = local / height;
            }
        }
        flow_lock_take();
        EbViewPos pos = flow_pos_at(y);
        flow_lock_drop();
        float percent = eb_plain_view_progress(engine, pos);
        place.percent = percent < 0.0f ? 0.0f : percent;
        // 刚量过这一章：总高跟着变。跟着滚动的这一问顺手把它带回来，
        // 主线程就不必为「内容多高了」再问一次引擎（那把锁可能正被画带子
        // 的握着）。
        flow_lock_take();
        place.total = flow_total();
        flow_lock_drop();
    }
    quire_engine_free(engine);
    return place;
}

// 资源上限：单页像素、图片缓存字节（解码后的 RGBA）。默认 4096×4096 与
// 24 MiB —— 一屏几张大图就把彼此挤出去了，上下滚一遍要重解一遍。
int32_t quire_set_limits(EbEngine *engine, int64_t max_page_pixels,
                         int64_t image_cache_bytes) {
    if (engine == NULL || max_page_pixels < 0 || image_cache_bytes < 0) {
        return -1;
    }
    return eb_plain_set_limits(engine, (uint64_t)max_page_pixels,
                               (uint64_t)image_cache_bytes);
}

void quire_selection_free(EbSelection *selection) {
    eb_plain_selection_free(selection);
}

static void layout_options(EbLayoutOptions *options, uint32_t spine,
                           float width, float height, float top, float right,
                           float bottom, float left, float font_scale,
                           float line_scale, float letter_px, float word_px,
                           uint32_t align, uint32_t rules, uint32_t profile) {
    memset(options, 0, sizeof(*options));
    options->size = (uint32_t)sizeof(*options);
    options->version = EB_LAYOUT_OPTIONS_VERSION;
    options->spine = spine;
    options->width = width;
    options->height = height;
    options->top = top;
    options->right = right;
    options->bottom = bottom;
    options->left = left;
    options->font_scale = font_scale;
    options->line_scale = line_scale;
    options->letter_px = letter_px;
    options->word_px = word_px;
    options->align = align;
    // 三个文本政策的三态位，和版式档案的选择：0 全是「跟随原书 / 跟随本书」。
    options->text_rules = rules;
    options->profile = profile;
}

// Lays a chapter out. Since 0.13.0 there is one layout per chapter — the content
// flow with page breakpoints — and the viewport is all that picks the window.
int32_t quire_layout(EbEngine *engine, uint32_t spine,
                     float width, float height, float top, float right,
                     float bottom, float left, float font_scale,
                     float line_scale, float letter_px, float word_px,
                     uint32_t align, uint32_t rules, uint32_t profile) {
    EbLayoutOptions options;
    layout_options(&options, spine, width, height, top, right, bottom,
                   left, font_scale, line_scale, letter_px, word_px, align,
                   rules, profile);
    return eb_plain_layout(engine, &options);
}

// Opens the scroll session at this viewport and style, and reads the chapter
// heights into the host's own table: the engine's places are chapter-local, the
// Scroll is one column.
int32_t quire_scroll_begin(EbEngine *engine, float width, float height,
                           float top, float right, float bottom, float left,
                           float font_scale, float line_scale, float letter_px,
                           float word_px, uint32_t align, uint32_t rules,
                           uint32_t profile) {
    EbLayoutOptions options;
    layout_options(&options, 0, width, height, top, right, bottom, left,
                   font_scale, line_scale, letter_px, word_px, align, rules,
                   profile);
    int32_t rc = eb_plain_view_begin(engine, &options);
    if (rc < 0) {
        return rc;
    }
    flow_table_build(engine);
    return (int32_t)flow_count;
}

// ---- the rest of the column, in book coordinates ----
//
// Everything below is the table and one engine call. They are the questions a
// frame asks about where it is (a chapter's top, what is under a finger, how far
// into the book); the band itself goes through `quire_flow_band_lease`.

// A chapter as the column shows it: where it starts, how tall. Asking measures
// that chapter (only that one) and puts the new height in the table.
QuireFlowChapter quire_flow_chapter(EbEngine *engine, uint32_t index) {
    QuireFlowChapter out = {0, UINT32_MAX, -1.0f, 0.0f};
    if (engine == NULL) {
        return out;
    }
    EbViewChapter chapter = eb_plain_view_chapter(engine, index);
    if (!chapter.ok) {
        return out;
    }
    flow_store_height(index, chapter.height);
    flow_lock_take();
    float top = index < flow_count ? flow_tops[index] : -1.0f;
    flow_lock_drop();
    out.ok = 1;
    out.spine = chapter.spine;
    out.top = top;
    out.height = chapter.height;
    return out;
}

// The column's height: measured chapters, estimates for the rest.
float quire_flow_total(EbEngine *engine) {
    if (engine == NULL) {
        return -1.0f;
    }
    flow_table_ensure(engine);
    flow_lock_take();
    float total = flow_total();
    flow_lock_drop();
    return total;
}

// The chapter a book y falls in; -1 past the end or with no session.
int32_t quire_flow_spine_at(EbEngine *engine, float y) {
    if (engine == NULL) {
        return -1;
    }
    flow_table_ensure(engine);
    flow_lock_take();
    int32_t spine = flow_spine_at(y);
    flow_lock_drop();
    return spine;
}

// A line's box top in book coordinates; -1 when there's no such line.
float quire_flow_line_y(EbEngine *engine, uint32_t spine, uint32_t line) {
    if (engine == NULL) {
        return -1.0f;
    }
    EbViewPos pos = eb_plain_view_line(engine, spine, line);
    if (pos.spine == UINT32_MAX) {
        return -1.0f;
    }
    flow_lock_take();
    float top = pos.spine < flow_count ? flow_tops[pos.spine] : -1.0f;
    flow_lock_drop();
    return top < 0.0f ? -1.0f : top + pos.y;
}

// A chapter's "#fragment" in book coordinates; -1 when it has none.
float quire_flow_anchor_y(EbEngine *engine, uint32_t spine, const char *fragment) {
    if (engine == NULL || fragment == NULL) {
        return -1.0f;
    }
    EbViewPos pos = eb_plain_view_anchor(engine, spine, fragment);
    if (pos.spine == UINT32_MAX) {
        return -1.0f;
    }
    flow_lock_take();
    float top = pos.spine < flow_count ? flow_tops[pos.spine] : -1.0f;
    flow_lock_drop();
    return top < 0.0f ? -1.0f : top + pos.y;
}

// A book y as 0..1 of the book; -1 on error.
float quire_flow_progress(EbEngine *engine, float y) {
    if (engine == NULL) {
        return -1.0f;
    }
    flow_lock_take();
    EbViewPos pos = flow_pos_at(y);
    flow_lock_drop();
    return eb_plain_view_progress(engine, pos);
}

// Where a point in the column falls in the text: the chapter, the line, the
// byte, and the line's box top in book coordinates (-1 spine when nothing is
// there).
QuireFlowHit quire_flow_hit(EbEngine *engine, float x, float y) {
    QuireFlowHit out = {-1, 0, 0, -1.0f};
    if (engine == NULL) {
        return out;
    }
    flow_lock_take();
    EbViewPos pos = flow_pos_at(y);
    float top = flow_tops[pos.spine];
    flow_lock_drop();
    EbViewHit hit = eb_plain_view_hit(engine, pos, x, 0.0f);
    if (!hit.ok) {
        return out;
    }
    out.spine = (int32_t)hit.spine;
    out.line = hit.line;
    out.byte = hit.byte;
    out.y = top + hit.y;
    return out;
}

// The four parts of a snapshot. Each checks for the empty selection Asuka's
// optional handle gives for NULL.
const char *quire_selection_text(const EbSelection *selection) {
    return selection != NULL && selection->text != NULL ? selection->text : "";
}

uint32_t quire_selection_rect_count(const EbSelection *selection) {
    return selection != NULL ? selection->rect_count : 0;
}

EbSelectionRect quire_selection_rect(const EbSelection *selection, uint32_t index) {
    EbSelectionRect rect;
    memset(&rect, 0, sizeof(rect));
    if (selection == NULL || index >= selection->rect_count) {
        return rect;
    }
    return selection->rects[index];
}

EbLoc quire_selection_start(const EbSelection *selection) {
    EbLoc loc;
    memset(&loc, 0, sizeof(loc));
    if (selection != NULL) {
        loc = selection->start;
    } else {
        loc.page = -1;
        loc.progress = -1;
    }
    return loc;
}

EbLoc quire_selection_end(const EbSelection *selection) {
    EbLoc loc;
    memset(&loc, 0, sizeof(loc));
    if (selection != NULL) {
        loc = selection->end;
    } else {
        loc.page = -1;
        loc.progress = -1;
    }
    return loc;
}

// ---- Full-text search ----
//
// The scalar surface has no search call: the engine added it to the postcard
// enum (`Request::Search { query, limit }` → `Response::Search(SearchResults)`,
// both appended at the end so the old tags don't move). Asuka can't read a
// buffer behind a `Pointer`, so the request goes out from here and the answer
// is decoded into a handle whose fields come back one at a time — the same
// shape a selection's snapshot has.
//
// postcard is field order, varint lengths and varint unsigned integers; the
// only bytes written here are the variant tag, the query and the limit. The
// response is checked at every step: a short or malformed buffer is a failed
// search, never a read past the end.

// The two enum tags, counted from `crates/ebook-abi/src/protocol.rs`. They are
// ordinal — a variant inserted anywhere before `Search` moves them — so they
// are checked against the engine, not assumed:
//   grep -n "enum Request" -A 400 .../protocol.rs | grep -c "^    [A-Z]"
#define REQUEST_SEARCH 42u
#define RESPONSE_SEARCH 29u

// One hit as the engine sent it. Strings are copies: the response buffer is
// freed as soon as it has been read.
typedef struct {
    uint32_t spine;
    uint32_t node;
    uint32_t offset;
    uint32_t end;
    bool ellipsis_before;
    bool ellipsis_after;
    // "" when the chapter has no table-of-contents entry.
    char *chapter;
    char *before;
    char *text;
    char *after;
} QuireFindHit;

// A whole search: the hits, and what the engine did while finding them.
typedef struct {
    uint32_t count;
    QuireFindHit *hits;
    uint32_t truncated;
    uint32_t scanned;
    uint32_t skipped;
} QuireFind;

void quire_find_free(QuireFind *find) {
    if (find == NULL) {
        return;
    }
    for (uint32_t i = 0; i < find->count; i++) {
        free(find->hits[i].chapter);
        free(find->hits[i].before);
        free(find->hits[i].text);
        free(find->hits[i].after);
    }
    free(find->hits);
    free(find);
}

// A cursor over the response, bounded by its length.
typedef struct {
    const uint8_t *data;
    size_t len;
    size_t at;
    bool bad;
} PostcardReader;

// postcard's varint: little-endian base 128, high bit says "more".
static uint64_t read_varint(PostcardReader *reader) {
    uint64_t value = 0;
    unsigned shift = 0;
    while (reader->at < reader->len) {
        uint8_t byte = reader->data[reader->at++];
        value |= (uint64_t)(byte & 0x7f) << shift;
        if ((byte & 0x80) == 0) {
            return value;
        }
        shift += 7;
        if (shift > 63) {
            break;
        }
    }
    reader->bad = true;
    return 0;
}

static char *read_string(PostcardReader *reader) {
    uint64_t len = read_varint(reader);
    if (reader->bad || len > (uint64_t)(reader->len - reader->at)) {
        reader->bad = true;
        return NULL;
    }
    char *out = malloc((size_t)len + 1);
    if (out == NULL) {
        reader->bad = true;
        return NULL;
    }
    memcpy(out, reader->data + reader->at, (size_t)len);
    out[len] = '\0';
    reader->at += (size_t)len;
    return out;
}

static bool read_bool(PostcardReader *reader) {
    return read_varint(reader) != 0;
}

static char *empty_string(void) {
    char *out = malloc(1);
    if (out != NULL) {
        out[0] = '\0';
    }
    return out;
}

// One Response::Search, decoded. NULL on anything that isn't one.
static QuireFind *decode_find(const uint8_t *data, size_t len) {
    PostcardReader reader = {data, len, 0, false};
    if (read_varint(&reader) != RESPONSE_SEARCH || reader.bad) {
        return NULL;
    }
    QuireFind *find = calloc(1, sizeof(*find));
    if (find == NULL) {
        return NULL;
    }
    uint32_t count = (uint32_t)read_varint(&reader);
    // Every hit is more than one byte long: a count larger than the buffer is
    // not an answer this library sent.
    if (reader.bad || count > len) {
        free(find);
        return NULL;
    }
    if (count > 0) {
        find->hits = calloc(count, sizeof(*find->hits));
        if (find->hits == NULL) {
            free(find);
            return NULL;
        }
    }
    for (uint32_t i = 0; i < count && !reader.bad; i++) {
        QuireFindHit *hit = &find->hits[i];
        // Count the hit before filling it: a string that failed to read is
        // NULL, and freeing the ones already there is what free(NULL) does.
        find->count = i + 1;
        hit->spine = (uint32_t)read_varint(&reader);
        hit->node = (uint32_t)read_varint(&reader);
        hit->offset = (uint32_t)read_varint(&reader);
        hit->end = (uint32_t)read_varint(&reader);
        bool has_chapter = read_bool(&reader);
        hit->chapter = has_chapter ? read_string(&reader) : empty_string();
        hit->before = read_string(&reader);
        hit->text = read_string(&reader);
        hit->after = read_string(&reader);
        hit->ellipsis_before = read_bool(&reader);
        hit->ellipsis_after = read_bool(&reader);
        if (hit->chapter == NULL || hit->before == NULL || hit->text == NULL ||
            hit->after == NULL) {
            reader.bad = true;
        }
    }
    if (!reader.bad) {
        find->truncated = read_bool(&reader) ? 1 : 0;
        find->scanned = (uint32_t)read_varint(&reader);
        find->skipped = (uint32_t)read_varint(&reader);
    }
    if (reader.bad) {
        quire_find_free(find);
        return NULL;
    }
    return find;
}

static void put_varint(uint8_t *out, size_t *at, uint64_t value) {
    while (value >= 0x80) {
        out[(*at)++] = (uint8_t)((value & 0x7f) | 0x80);
        value >>= 7;
    }
    out[(*at)++] = (uint8_t)value;
}

// Raises `Request::Search` and keeps the answer. NULL when the engine refused
// it (or the answer didn't parse); an empty query is the engine's own answer:
// no hits, nothing scanned.
QuireFind *quire_search(EbEngine *engine, const char *query, uint32_t limit) {
    if (engine == NULL || query == NULL) {
        return NULL;
    }
    size_t query_len = strlen(query);
    // postcard writes the length as a varint; five bytes holds a u32, and a
    // query that doesn't fit one isn't a query this app can pass anyway.
    if (query_len > UINT32_MAX) {
        return NULL;
    }
    uint8_t *request = malloc(1 + 5 + query_len + 5);
    if (request == NULL) {
        return NULL;
    }
    size_t at = 0;
    put_varint(request, &at, REQUEST_SEARCH);
    put_varint(request, &at, query_len);
    memcpy(request + at, query, query_len);
    at += query_len;
    put_varint(request, &at, limit);

    size_t response_len = 0;
    uint8_t *response = eb_request(engine, request, at, &response_len);
    free(request);
    if (response == NULL || response_len == 0) {
        eb_free(response, response_len);
        return NULL;
    }
    QuireFind *find = decode_find(response, response_len);
    eb_free(response, response_len);
    return find;
}

// 这本书正文的基准字号（px）。设置里的字号是绝对值：引擎的 `font_scale`
// 是倍率，宿主除以这个基准，19 就是 19。取不到时回 0，宿主按 16 算。
//
// `Request::BaseFontSize` 只在 postcard 面上（标量面没有这个调用）：
// tag 15，无载荷；`Response::Number(f32)` 是 tag 16 加 4 字节小端。
float quire_base_font_size(EbEngine *engine) {
    if (engine == NULL) {
        return 0.0f;
    }
    const uint8_t request = 15;
    size_t response_len = 0;
    uint8_t *response = eb_request(engine, &request, 1, &response_len);
    if (response == NULL) {
        return 0.0f;
    }
    float value = 0.0f;
    if (response_len == 5 && response[0] == 16) {
        memcpy(&value, response + 1, sizeof(value));
    }
    eb_free(response, response_len);
    return value;
}

static const QuireFindHit *find_hit(const QuireFind *find, uint32_t index) {
    if (find == NULL || index >= find->count) {
        return NULL;
    }
    return &find->hits[index];
}

uint32_t quire_find_count(const QuireFind *find) {
    return find != NULL ? find->count : 0;
}

uint32_t quire_find_spine(const QuireFind *find, uint32_t index) {
    const QuireFindHit *hit = find_hit(find, index);
    return hit != NULL ? hit->spine : 0;
}

uint32_t quire_find_node(const QuireFind *find, uint32_t index) {
    const QuireFindHit *hit = find_hit(find, index);
    return hit != NULL ? hit->node : 0;
}

uint32_t quire_find_offset(const QuireFind *find, uint32_t index) {
    const QuireFindHit *hit = find_hit(find, index);
    return hit != NULL ? hit->offset : 0;
}

uint32_t quire_find_end(const QuireFind *find, uint32_t index) {
    const QuireFindHit *hit = find_hit(find, index);
    return hit != NULL ? hit->end : 0;
}

const char *quire_find_chapter(const QuireFind *find, uint32_t index) {
    const QuireFindHit *hit = find_hit(find, index);
    return hit != NULL ? hit->chapter : "";
}

const char *quire_find_before(const QuireFind *find, uint32_t index) {
    const QuireFindHit *hit = find_hit(find, index);
    return hit != NULL ? hit->before : "";
}

const char *quire_find_text(const QuireFind *find, uint32_t index) {
    const QuireFindHit *hit = find_hit(find, index);
    return hit != NULL ? hit->text : "";
}

const char *quire_find_after(const QuireFind *find, uint32_t index) {
    const QuireFindHit *hit = find_hit(find, index);
    return hit != NULL ? hit->after : "";
}

// Bit 0: the context before was cut; bit 1: the one after was.
uint32_t quire_find_flags(const QuireFind *find, uint32_t index) {
    const QuireFindHit *hit = find_hit(find, index);
    if (hit == NULL) {
        return 0;
    }
    return (hit->ellipsis_before ? 1u : 0u) | (hit->ellipsis_after ? 2u : 0u);
}

uint32_t quire_find_truncated(const QuireFind *find) {
    return find != NULL ? find->truncated : 0;
}

uint32_t quire_find_scanned(const QuireFind *find) {
    return find != NULL ? find->scanned : 0;
}

uint32_t quire_find_skipped(const QuireFind *find) {
    return find != NULL ? find->skipped : 0;
}

// A `const char *` a by-value struct carried, as the string it is. The bytes
// are still the library's (a handle's pool, or the empty string); Asuka copies
// them into a string at the call.
const char *quire_cstr(const void *pointer) {
    return pointer != NULL ? (const char *)pointer : "";
}

