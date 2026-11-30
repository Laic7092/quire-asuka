// The book engine's C ABI, shaped for Asuka.
//
// ebook-engine 0.7.1's scalar surface takes an opaque `EbEngine *` and, for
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
// `ebook_abi.h` beside this file is the 0.7.1 header (ABI 4): the library for
// the host is in `lib/<target>/`, and both are the same release. An ABI 3
// library is still served through the legacy layout struct below: its Chinese
// typography has no text-policy fields, so the reader's choices are ignored
// and the app's startup check says the ABI doesn't match.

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

// Draws one band on the thread that took the lease, and gives the lease back
// even when the band fails. A cancelled `spawn` still runs to its end, so the
// lease can't outlive the work.
int32_t quire_flow_band_lease(uint64_t address, float y, float height,
                              float scale, uint32_t ink, uint32_t paper,
                              bool bold, const char *path) {
    EbEngine *engine = (EbEngine *)(uintptr_t)address;
    int32_t rc = -1;
    if (engine != NULL && height > 0) {
        rc = eb_plain_scroll_band_raw(engine, y, height, scale, ink, paper,
                                      bold, path);
    }
    quire_engine_free(engine);
    return rc;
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
        int32_t spine = eb_plain_scroll_spine_at(engine, y);
        if (spine >= 0) {
            // 这一章可能还是估计值：量它（只量它），章内比例才说得准。
            EbScrollChapter chapter = eb_plain_scroll_chapter(engine, (uint32_t)spine);
            place.spine = spine;
            if (chapter.ok && chapter.height > 0.0f) {
                float local = y - chapter.top;
                if (local < 0.0f) {
                    local = 0.0f;
                }
                if (local > chapter.height) {
                    local = chapter.height;
                }
                place.within = local / chapter.height;
            }
        }
        float percent = eb_plain_scroll_progress(engine, y);
        place.percent = percent < 0.0f ? 0.0f : percent;
        // 刚量过这一章：总高跟着变。跟着滚动的这一问顺手把它带回来，
        // 主线程就不必为「内容多高了」再问一次引擎（那把锁可能正被画带子
        // 的握着）。
        float total = eb_plain_scroll_total_height(engine);
        place.total = total < 0.0f ? 0.0f : total;
    }
    quire_engine_free(engine);
    return place;
}

// 量一章（排版），给 spawn 用：读者下面那一两章的排版不发生在主线程上。
// 量过的高度是实测值，它后面的章起点就不再是估计的 —— 带子不会改名重画，
// 读者也不会在两帧之间被挪一下。
int32_t quire_flow_measure_lease(uint64_t address, uint32_t spine) {
    EbEngine *engine = (EbEngine *)(uintptr_t)address;
    int32_t rc = -1;
    if (engine != NULL) {
        EbScrollChapter chapter = eb_plain_scroll_chapter(engine, spine);
        rc = chapter.ok ? 0 : -2;
    }
    quire_engine_free(engine);
    return rc;
}

// 窗口里的一章。布局与 `EbScrollChapter` 同一种形状；Asuka 的 extern struct
// 带不了数组，所以窗口是一章一问，问到一个 `ok == 0` 为止。
typedef struct {
    int32_t ok;     /* 0：这一章没有（n 超出窗口），其余字段无意义 */
    uint32_t spine; /* 全书的章下标 */
    float top;      /* 全书流坐标里的起点 */
    float height;   /* 内容高度 */
} QuireChapter;

// 流坐标 `[y, y + height)` 覆盖到的第 `n` 章（按全书顺序）。
//
// 带子的名字从此是「章 + 章内偏移」，不是「全书的 y」：前面某一章被实测时，
// 下面的章整体上下移，命名不该跟着变 —— 内容没变，变的只是它在流坐标里的
// 位置。要知道每一章的起点才拼得出这个名字，而 `eb_plain_scroll_chapter`
// 只给一章。Asuka 的 extern struct 过不去数组，宿主就按 n = 0, 1, 2 … 逐章
// 问，问到一个 `ok == 0` 为止（一窗最多几章）。
//
// 一次询问会走到 n 那一章为止：`scroll_chapter` 会把没量过的章排出来，而
// 同一个 n 再问不重排（高度索引里已是实测值）。窗外的章不动。
//
// 这一问**不动引用计数**：一个窗口要问好几章，每问一次就借还一次 lease 的
// 话，句柄和 lease 一起归零，书会在问完第二章时被关掉。宿主借一次
// （`quire_engine_lease`），问完用 `quire_flow_lease_free` 还一次。这一串
// 调用都在同一个 `spawn` 里，中间没有 await：`spawn` 被取消也会跑完，lease
// 不会漏。
QuireChapter quire_flow_window_chapter_lease(uint64_t address, float y,
                                             float height, int32_t n) {
    QuireChapter none = {0, UINT32_MAX, 0.0f, 0.0f};
    EbEngine *engine = (EbEngine *)(uintptr_t)address;
    if (engine == NULL || n < 0 || !(height > 0.0f)) {
        return none;
    }
    uint32_t count = eb_plain_scroll_chapter_count(engine);
    int32_t start = eb_plain_scroll_spine_at(engine, y);
    if (start < 0) {
        // 走到卷尾之外了：最后一章就是窗口里的第一张。
        if (count == 0) {
            return none;
        }
        start = (int32_t)count - 1;
    }
    float bottom = y + height;
    int32_t seen = 0;
    QuireChapter found = none;
    for (uint32_t index = (uint32_t)start; index < count; index++) {
        EbScrollChapter chapter = eb_plain_scroll_chapter(engine, index);
        if (chapter.spine == UINT32_MAX) {
            break;
        }
        if (index != (uint32_t)start && chapter.top >= bottom) {
            break;
        }
        if (seen == n) {
            QuireChapter hit = {1, chapter.spine, chapter.top,
                                chapter.ok ? chapter.height : 0.0f};
            found = hit;
            break;
        }
        seen++;
    }
    return found;
}

// 还掉一个借来的 lease（`quire_engine_lease` 借的那一个）。窗口查询借一次
// 问好几章，问完在这里还；和 `quire_engine_free` 是同一件事，只是入口能被
// Asuka 的 `spawn` 用整数地址调。
void quire_flow_lease_free(uint64_t address) {
    quire_engine_free((EbEngine *)(uintptr_t)address);
}

// 预热一块带子里的图片：解码进缓存，不画。给 spawn 用 —— 读者停下来的
// 时候问他下面那一两屏，等他滑到那里，画带子就只剩一次拷贝。返回真解了几
// 张（缓存里已有的算 0），出错 -1。
int32_t quire_flow_prefetch_lease(uint64_t address, float y, float height,
                                  float scale) {
    EbEngine *engine = (EbEngine *)(uintptr_t)address;
    int32_t rc = -1;
    if (engine != NULL) {
        rc = eb_plain_scroll_prefetch(engine, y, height, scale);
    }
    quire_engine_free(engine);
    return rc;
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

// 0.7.0（ABI 4）在 EbLayoutOptions 尾部加了两个字段。ABI 3 的库按它自己
// 那份结构的 size 校验，也按旧偏移读滚动切片里 y 之后的字段——所以老库必须
// 拿到老结构，不能只是「多传两个数」。两份结构在这里各写一遍，靠
// eb_abi_version()（两个版本都导出了）选：老库上排版照旧，只是读者选的文本
// 政策和版式档案不生效，启动时那条 ABI 不匹配的提示会说这件事。
typedef struct {
    uint32_t size;
    uint32_t version;
    uint32_t spine;
    uint32_t scroll;
    float width;
    float height;
    float top;
    float right;
    float bottom;
    float left;
    float font_scale;
    float line_scale;
    float letter_px;
    float word_px;
    uint32_t align;
} QuireLayoutOptionsV3;

typedef struct {
    uint32_t size;
    uint32_t version;
    QuireLayoutOptionsV3 layout;
    float y;
    float slice_height;
    float scale;
    uint32_t ink;
    uint32_t paper;
    bool bold;
} QuireScrollSliceV3;

static int layout_has_rules(void) {
    return eb_abi_version() >= 4;
}

static void layout_options_v3(QuireLayoutOptionsV3 *options, uint32_t spine,
                              uint32_t scroll, float width, float height,
                              float top, float right, float bottom, float left,
                              float font_scale, float line_scale,
                              float letter_px, float word_px, uint32_t align) {
    memset(options, 0, sizeof(*options));
    options->size = (uint32_t)sizeof(*options);
    options->version = EB_LAYOUT_OPTIONS_VERSION;
    options->spine = spine;
    options->scroll = scroll;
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
}

static void layout_options(EbLayoutOptions *options, uint32_t spine, uint32_t scroll,
                           float width, float height, float top, float right,
                           float bottom, float left, float font_scale,
                           float line_scale, float letter_px, float word_px,
                           uint32_t align, uint32_t rules, uint32_t profile) {
    memset(options, 0, sizeof(*options));
    options->size = (uint32_t)sizeof(*options);
    options->version = EB_LAYOUT_OPTIONS_VERSION;
    options->spine = spine;
    options->scroll = scroll;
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

// Lays a chapter out; `scroll` picks the page flow or the chapter's column.
int32_t quire_layout(EbEngine *engine, uint32_t spine, uint32_t scroll,
                     float width, float height, float top, float right,
                     float bottom, float left, float font_scale,
                     float line_scale, float letter_px, float word_px,
                     uint32_t align, uint32_t rules, uint32_t profile) {
    if (!layout_has_rules()) {
        QuireLayoutOptionsV3 legacy;
        layout_options_v3(&legacy, spine, scroll, width, height, top, right,
                          bottom, left, font_scale, line_scale, letter_px,
                          word_px, align);
        return eb_plain_layout(engine, (const EbLayoutOptions *)&legacy);
    }
    EbLayoutOptions options;
    layout_options(&options, spine, scroll, width, height, top, right, bottom,
                   left, font_scale, line_scale, letter_px, word_px, align,
                   rules, profile);
    return eb_plain_layout(engine, &options);
}

// Opens the whole-book scroll session at this viewport and style.
int32_t quire_scroll_begin(EbEngine *engine, float width, float height,
                           float top, float right, float bottom, float left,
                           float font_scale, float line_scale, float letter_px,
                           float word_px, uint32_t align, uint32_t rules,
                           uint32_t profile) {
    if (!layout_has_rules()) {
        QuireLayoutOptionsV3 legacy;
        layout_options_v3(&legacy, 0, 0, width, height, top, right, bottom, left,
                          font_scale, line_scale, letter_px, word_px, align);
        return eb_plain_scroll_begin(engine, (const EbLayoutOptions *)&legacy);
    }
    EbLayoutOptions options;
    layout_options(&options, 0, 0, width, height, top, right, bottom, left,
                   font_scale, line_scale, letter_px, word_px, align, rules,
                   profile);
    return eb_plain_scroll_begin(engine, &options);
}

// Lays a chapter out and takes one scroll window of it, in one call.
int32_t quire_scroll_slice(EbEngine *engine, uint32_t spine, float width,
                           float height, float top, float right, float bottom,
                           float left, float font_scale, float line_scale,
                           float letter_px, float word_px, uint32_t align,
                           uint32_t rules, uint32_t profile, float y,
                           float slice_height, float scale, uint32_t ink,
                           uint32_t paper, bool bold, const char *path) {
    if (!layout_has_rules()) {
        QuireScrollSliceV3 legacy;
        memset(&legacy, 0, sizeof(legacy));
        legacy.size = (uint32_t)sizeof(legacy);
        legacy.version = EB_SCROLL_SLICE_OPTIONS_VERSION;
        layout_options_v3(&legacy.layout, spine, 1, width, height, top, right,
                          bottom, left, font_scale, line_scale, letter_px,
                          word_px, align);
        legacy.y = y;
        legacy.slice_height = slice_height;
        legacy.scale = scale;
        legacy.ink = ink;
        legacy.paper = paper;
        legacy.bold = bold;
        return eb_plain_scroll_slice_raw(engine,
                                         (const EbScrollSliceOptions *)&legacy,
                                         path);
    }
    EbScrollSliceOptions options;
    memset(&options, 0, sizeof(options));
    options.size = (uint32_t)sizeof(options);
    options.version = EB_SCROLL_SLICE_OPTIONS_VERSION;
    layout_options(&options.layout, spine, 1, width, height, top, right, bottom,
                   left, font_scale, line_scale, letter_px, word_px, align,
                   rules, profile);
    options.y = y;
    options.slice_height = slice_height;
    options.scale = scale;
    options.ink = ink;
    options.paper = paper;
    options.bold = bold;
    return eb_plain_scroll_slice_raw(engine, &options, path);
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

// The two enum tags, counted from `crates/ebook-abi/src/protocol.rs` (search
// was appended to both enums, so these stay put as variants are added).
#define REQUEST_SEARCH 41u
#define RESPONSE_SEARCH 30u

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

