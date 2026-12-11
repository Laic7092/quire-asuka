// The book engine's C ABI, shaped for Asuka.
//
// ebook-engine 0.14.2's scalar surface takes an opaque `EbEngine *` and, for
// layout, a `const EbLayoutOptions *`; a selection is an `EbViewSelection *` whose
// rectangles and text only the library can read. Asuka's `extern` passes
// structs by value and can't read memory behind a `Pointer`, so this file is
// the thin adapter:
//
//   * the layout options (size/version + viewport + style) are built here from
//     scalars, so engine.asuka keeps its flat `beginView(...)` call;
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
// `ebook_abi.h` beside this file is the 0.14.2 header (ABI 8): the library for
// the host is in `lib/<target>/`, and both are the same release. From 0.13.0 a
// chapter has one layout — a chapter-local content flow plus page breakpoints
// — so the old `flow_*` names are `view_*` here, and `EbPageInfo` carries the
// page's `start` in that flow. A library built for another ABI is a build
// mistake, and the app's startup check says so.

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ebook_abi.h"

// Where a chapter-local point falls in the text.
typedef struct {
    int32_t spine; /* -1：这里没有字 */
    uint32_t line;
    uint32_t byte;
    float y;       /* 行盒顶边，章内坐标 */
    uint32_t node;
    uint32_t offset;
} QuireViewHit;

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

static bool parse_locator(const char *text, EbLocator *out);
static const char *format_locator(EbLocator locator);
const char *quire_view_locator_at(EbEngine *engine, uint32_t spine,
                                  uint32_t page, float x, float y);
const char *quire_view_locator_range(EbEngine *engine, uint32_t spine,
                                     uint32_t a_line, uint32_t a_byte,
                                     uint32_t b_line, uint32_t b_byte);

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

int32_t quire_set_limits(EbEngine *engine, int64_t max_page_pixels,
                         int64_t image_cache_bytes) {
    if (engine == NULL || max_page_pixels < 0 || image_cache_bytes < 0) {
        return -1;
    }
    return eb_plain_set_limits(engine, (uint64_t)max_page_pixels,
                               (uint64_t)image_cache_bytes);
}

void quire_selection_free(EbViewSelection *selection) {
    eb_plain_view_selection_free(selection);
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

// ---- 统一视口：章内坐标 ----
//
// The engine's view is chapter-local: a place is (spine, y). The reader owns
// the column (it mounts chapters and sums the heights it measured), so nothing
// here keeps a book-flow table. Every call below is a thin pass-through: the
// page breakpoints of a chapter are the viewport's, and `page_*` answers for
// the chapter the call names.

int32_t quire_view_begin(EbEngine *engine, float width, float height,
                         float top, float right, float bottom, float left,
                         float font_scale, float line_scale, float letter_px,
                         float word_px, uint32_t align, uint32_t rules,
                         uint32_t profile) {
    EbLayoutOptions options;
    layout_options(&options, 0, width, height, top, right, bottom, left,
                   font_scale, line_scale, letter_px, word_px, align, rules,
                   profile);
    return eb_plain_view_begin(engine, &options);
}

// 一章实测的内容高度；-1 表示没有这一章（或排不出来）。
float quire_view_chapter(EbEngine *engine, uint32_t spine) {
    EbViewChapter chapter = eb_plain_view_chapter(engine, spine);
    return chapter.ok ? chapter.height : -1.0f;
}

// 画一章内的一屏。位置就是 (spine, y)，没有全书坐标要换算。
int32_t quire_view_band_lease(uint64_t address, uint32_t spine, float y,
                              float height, float scale, uint32_t ink,
                              uint32_t paper, bool bold, bool skip_images,
                              const char *path) {
    EbEngine *engine = (EbEngine *)(uintptr_t)address;
    int32_t rc = -1;
    if (engine != NULL && height > 0 &&
        spine < eb_plain_view_chapter_count(engine)) {
        EbViewTileOptions options;
        memset(&options, 0, sizeof(options));
        options.size = (uint32_t)sizeof(options);
        options.version = EB_VIEW_TILE_OPTIONS_VERSION;
        options.pos.spine = spine;
        options.pos.y = y;
        options.height = height;
        options.scale = scale;
        options.ink = ink;
        options.paper = paper;
        options.bold = bold;
        options.skip_images = skip_images;
        rc = eb_plain_view_tile(engine, &options, path);
    }
    quire_engine_free(engine);
    return rc;
}

// 画面换代：正在画的那一块在解下一张图之前停下。
void quire_view_cancel(EbEngine *engine) {
    eb_plain_view_cancel(engine);
}

// 章内一点 → 原文行：章号、行号、行内字节，行盒顶边也在章内坐标里。
QuireViewHit quire_view_hit(EbEngine *engine, uint32_t spine, float y, float x) {
    QuireViewHit out = {-1, 0, 0, -1.0f, 0, 0};
    if (engine == NULL || spine >= eb_plain_view_chapter_count(engine)) {
        return out;
    }
    EbViewPos pos;
    pos.spine = spine;
    pos.y = y;
    EbViewHit hit = eb_plain_view_hit(engine, pos, x, 0.0f);
    if (!hit.ok) {
        return out;
    }
    out.spine = (int32_t)hit.spine;
    out.line = hit.line;
    out.byte = hit.byte;
    out.y = hit.y;
    out.node = hit.node;
    out.offset = hit.offset;
    return out;
}

// 章内一点下的链接（"" 没有）。指针属于引擎，书关之前有效。
const char *quire_view_link_at(EbEngine *engine, uint32_t spine, float y, float x) {
    if (engine == NULL || spine >= eb_plain_view_chapter_count(engine)) {
        return "";
    }
    EbViewPos pos;
    pos.spine = spine;
    pos.y = y;
    return eb_plain_view_link_at(engine, pos, x, 0.0f);
}

// 章内一行的行盒顶边；-1 没有这一行。
float quire_view_line_y(EbEngine *engine, uint32_t spine, uint32_t line) {
    if (engine == NULL || spine >= eb_plain_view_chapter_count(engine)) {
        return -1.0f;
    }
    EbViewPos pos = eb_plain_view_line(engine, spine, line);
    return pos.spine == UINT32_MAX ? -1.0f : pos.y;
}

// 章内 "#fragment" 的 y；-1 这一章没有这个锚点。
float quire_view_anchor_y(EbEngine *engine, uint32_t spine, const char *fragment) {
    if (engine == NULL || fragment == NULL ||
        spine >= eb_plain_view_chapter_count(engine)) {
        return -1.0f;
    }
    EbViewPos pos = eb_plain_view_anchor(engine, spine, fragment);
    return pos.spine == UINT32_MAX ? -1.0f : pos.y;
}

// 章内一点 → 全书进度 0..1；-1 出错。
float quire_view_progress(EbEngine *engine, uint32_t spine, float y) {
    if (engine == NULL || spine >= eb_plain_view_chapter_count(engine)) {
        return -1.0f;
    }
    EbViewPos pos;
    pos.spine = spine;
    pos.y = y;
    return eb_plain_view_progress(engine, pos);
}

// 一章在视口里的页数；0 没有这一章。
uint32_t quire_view_page_count(EbEngine *engine, uint32_t spine) {
    return eb_plain_view_page_count(engine, spine);
}

// 章内 y 落在哪一页；-1 表示没有这一章（C 这边把 UINT32_MAX 收成 -1）。
int32_t quire_view_page_at(EbEngine *engine, uint32_t spine, float y) {
    uint32_t page = eb_plain_view_page_at(engine, spine, y);
    return page == UINT32_MAX ? -1 : (int32_t)page;
}

// 一章里一页的元数据（start 是页顶在章内的位置）。
EbPageInfo quire_view_page_info(EbEngine *engine, uint32_t spine, uint32_t page) {
    return eb_plain_view_page_info(engine, spine, page);
}

// 一章里一页的位图。
int32_t quire_view_page_raw(EbEngine *engine, uint32_t spine, uint32_t page,
                            float scale, uint32_t ink, uint32_t paper,
                            bool bold, const char *path) {
    return eb_plain_view_page_raw(engine, spine, page, scale, ink, paper, bold,
                                  path);
}

// 稳定 locator → 页/行/字节；显式用 locator 自己带的章。
EbLoc quire_view_locate(EbEngine *engine, const char *locator) {
    EbLoc loc = {-1, 0, 0, -1.0f};
    EbLocator parsed;
    if (engine == NULL || !parse_locator(locator, &parsed)) {
        return loc;
    }
    return eb_plain_view_locate(engine, parsed);
}

// 两个章内行位置 → 选区；矩形是章内流坐标，每块带 spine。
EbViewSelection *quire_view_selection(EbEngine *engine, uint32_t spine,
                                      uint32_t a_line, uint32_t a_byte,
                                      uint32_t b_line, uint32_t b_byte) {
    if (engine == NULL) {
        return NULL;
    }
    EbLocator a = eb_plain_view_locator(engine, spine, a_line, a_byte);
    EbLocator b = eb_plain_view_locator(engine, spine, b_line, b_byte);
    if (a.spine == UINT32_MAX || b.spine == UINT32_MAX) {
        return NULL;
    }
    return eb_plain_view_select(engine, a, b);
}

static bool parse_locator(const char *text, EbLocator *out) {
    if (text == NULL) {
        return false;
    }
    unsigned spine, node, offset;
    if (sscanf(text, "%u:%u:%u", &spine, &node, &offset) != 3) {
        return false;
    }
    out->spine = spine;
    out->node = node;
    out->offset = offset;
    return true;
}

// `spine:node:offset`，给书签字符串和跨章选区用；正式路径直接拿 locator 结构。
static const char *format_locator(EbLocator locator) {
    static char ring[8][64];
    static unsigned cursor;
    char *out = ring[cursor++ % 8];
    snprintf(out, 64, "%u:%u:%u", locator.spine, locator.node, locator.offset);
    return out;
}

// 两个稳定 locator → 跨章选区。和 `viewSelect` 的矩形一样是章内坐标。
EbViewSelection *quire_view_select_locator(EbEngine *engine, const char *a,
                                           const char *b) {
    EbLocator left, right;
    if (engine == NULL || !parse_locator(a, &left) ||
        !parse_locator(b, &right)) {
        return NULL;
    }
    return eb_plain_view_select(engine, left, right);
}

// 量过的高度落盘，下次同样的屏和字直接是实测值。
int32_t quire_view_index_write(EbEngine *engine, const char *path) {
    return eb_plain_view_index_write(engine, path);
}

int32_t quire_view_index_read(EbEngine *engine, const char *path) {
    return eb_plain_view_index_read(engine, path);
}

// The parts of a snapshot. Each checks for the empty selection Asuka's
// optional handle gives for NULL.
const char *quire_selection_text(const EbViewSelection *selection) {
    return selection != NULL && selection->text != NULL ? selection->text : "";
}

uint32_t quire_selection_rect_count(const EbViewSelection *selection) {
    return selection != NULL ? selection->rect_count : 0;
}

EbViewSelectionRect quire_selection_rect(const EbViewSelection *selection,
                                         uint32_t index) {
    EbViewSelectionRect rect;
    memset(&rect, 0, sizeof(rect));
    if (selection == NULL || index >= selection->rect_count) {
        return rect;
    }
    return selection->rects[index];
}

const char *quire_selection_start_text(const EbViewSelection *selection) {
    if (selection == NULL || !selection->ok) {
        return "";
    }
    return format_locator(selection->start);
}

const char *quire_selection_end_text(const EbViewSelection *selection) {
    if (selection == NULL || !selection->ok) {
        return "";
    }
    return format_locator(selection->end);
}

EbLocator quire_selection_start(const EbViewSelection *selection) {
    EbLocator locator = {UINT32_MAX, 0, 0};
    if (selection != NULL && selection->ok) {
        locator = selection->start;
    }
    return locator;
}

EbLocator quire_selection_end(const EbViewSelection *selection) {
    EbLocator locator = {UINT32_MAX, 0, 0};
    if (selection != NULL && selection->ok) {
        locator = selection->end;
    }
    return locator;
}

// 一行的原文；显式带章。
const char *quire_view_line_text(EbEngine *engine, uint32_t spine,
                                 uint32_t line) {
    return eb_plain_view_line_text(engine, spine, line);
}

// 页内点 → 稳定 locator；显式带章。
const char *quire_view_locator(EbEngine *engine, uint32_t spine, uint32_t line,
                              uint32_t byte) {
    if (engine == NULL) {
        return "";
    }
    EbLocator locator = eb_plain_view_locator(engine, spine, line, byte);
    if (locator.spine == UINT32_MAX) {
        return "";
    }
    return format_locator(locator);
}

const char *quire_view_locator_at(EbEngine *engine, uint32_t spine,
                                  uint32_t page, float x, float y) {
    if (engine == NULL) {
        return "";
    }
    EbPageInfo info = eb_plain_view_page_info(engine, spine, page);
    if (!info.ok) {
        return "";
    }
    EbViewPos pos = {spine, info.start};
    EbViewHit hit = eb_plain_view_hit(engine, pos, x, y);
    if (!hit.ok) {
        return "";
    }
    EbLocator locator = {hit.spine, hit.node, hit.offset};
    return format_locator(locator);
}

// 两个章内行位置 → `a|b`，显式带章。
const char *quire_view_locator_range(EbEngine *engine, uint32_t spine,
                                     uint32_t a_line, uint32_t a_byte,
                                     uint32_t b_line, uint32_t b_byte) {
    if (engine == NULL) {
        return "";
    }
    EbLoc a = {0, a_line, a_byte, 0.0f};
    EbLoc b = {0, b_line, b_byte, 0.0f};
    EbLocatorRange range = eb_plain_view_locator_range(engine, spine, a, b);
    if (!range.ok) {
        return "";
    }
    static char ring[8][160];
    static unsigned cursor;
    char *out = ring[cursor++ % 8];
    snprintf(out, 160, "%s|%s", format_locator(range.start),
             format_locator(range.end));
    return out;
}

// 显式带章的锚点行号。
int32_t quire_view_fragment_line(EbEngine *engine, uint32_t spine,
                                 const char *fragment) {
    if (engine == NULL || fragment == NULL) {
        return -1;
    }
    return eb_plain_view_fragment_line(engine, spine, fragment);
}

// 显式带章的书内链接。
EbLink quire_view_resolve_link(EbEngine *engine, uint32_t spine,
                               const char *href) {
    return eb_plain_view_resolve_link(engine, spine, href);
}

uint32_t quire_view_image_count(EbEngine *engine, uint32_t spine) {
    return eb_plain_view_image_count(engine, spine);
}

EbImageInfo quire_view_image_info(EbEngine *engine, uint32_t spine,
                                  uint32_t index) {
    return eb_plain_view_image_info(engine, spine, index);
}

int32_t quire_view_image_full_write(EbEngine *engine, uint32_t spine,
                                    uint32_t image_id, const char *path) {
    return eb_plain_view_image_full_write(engine, spine, image_id, path);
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
#define REQUEST_SEARCH 29u
#define RESPONSE_SEARCH 20u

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
// tag 2，无载荷；`Response::Number(f32)` 是 tag 7 加 4 字节小端。
float quire_base_font_size(EbEngine *engine) {
    if (engine == NULL) {
        return 0.0f;
    }
    const uint8_t request = 2;
    size_t response_len = 0;
    uint8_t *response = eb_request(engine, &request, 1, &response_len);
    if (response == NULL) {
        return 0.0f;
    }
    float value = 0.0f;
    if (response_len == 5 && response[0] == 7) {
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


// ---- 窗口会话 ----
//
// The reader no longer keeps the column: the engine's ViewSession mounts the
// chapters, sums their measured heights and hands back the tiles for the
// window. Each call passes the engine handle because the session only holds
// the column/frame state; the book still lives in EbEngine.

typedef struct {
    uint64_t key;
    uint32_t spine;
    uint32_t width;
    uint32_t height;
    float y;
    float top;
    float points_height;
    int64_t len;
} QuireSessionTile;

typedef struct {
    uint32_t spine;
    float y;
} QuireViewPosition;

static void session_options(EbLayoutOptions *options, float width, float height,
                            float top, float right, float bottom, float left,
                            float font_scale, float line_scale, float letter_px,
                            float word_px, uint32_t align, uint32_t rules,
                            uint32_t profile) {
    layout_options(options, 0, width, height, top, right, bottom, left,
                   font_scale, line_scale, letter_px, word_px, align, rules,
                   profile);
}

EbSession *quire_session_new(float width, float height, float top, float right,
                             float bottom, float left, float font_scale,
                             float line_scale, float letter_px, float word_px,
                             uint32_t align, uint32_t rules, uint32_t profile) {
    EbLayoutOptions options;
    session_options(&options, width, height, top, right, bottom, left,
                    font_scale, line_scale, letter_px, word_px, align, rules,
                    profile);
    return eb_plain_session_new(&options);
}

void quire_session_free(EbSession *session) {
    eb_plain_session_free(session);
}

int32_t quire_session_open(EbSession *session, EbEngine *engine, uint32_t spine,
                           float y) {
    EbViewPos pos;
    pos.spine = spine;
    pos.y = y;
    return eb_plain_session_open(session, engine, pos);
}

int32_t quire_session_scroll_to(EbSession *session, EbEngine *engine,
                                float offset) {
    return eb_plain_session_scroll_to(session, engine, offset);
}

int32_t quire_session_scroll_by(EbSession *session, EbEngine *engine, float dy) {
    return eb_plain_session_scroll_by(session, engine, dy);
}

int32_t quire_session_set_view(EbSession *session, EbEngine *engine, float width,
                               float height, float top, float right, float bottom,
                               float left, float font_scale, float line_scale,
                               float letter_px, float word_px, uint32_t align,
                               uint32_t rules, uint32_t profile) {
    EbLayoutOptions options;
    session_options(&options, width, height, top, right, bottom, left,
                    font_scale, line_scale, letter_px, word_px, align, rules,
                    profile);
    return eb_plain_session_set_view(session, engine, &options);
}

int32_t quire_session_set_theme(EbSession *session, uint32_t ink, uint32_t paper,
                                bool bold) {
    return eb_plain_session_set_theme(session, ink, paper, bold);
}

int32_t quire_session_set_scale(EbSession *session, float scale) {
    return eb_plain_session_set_scale(session, scale);
}

int32_t quire_session_set_tile_height(EbSession *session, float height) {
    return eb_plain_session_set_tile_height(session, height);
}

int32_t quire_session_set_cache_limit(EbSession *session, int64_t bytes) {
    if (bytes < 0) {
        return -1;
    }
    return eb_plain_session_set_cache_limit(session, (size_t)bytes);
}

QuireViewPosition quire_session_position(EbSession *session) {
    QuireViewPosition out = {UINT32_MAX, 0.0f};
    EbViewPos pos = eb_plain_session_position(session);
    out.spine = pos.spine;
    out.y = pos.y;
    return out;
}

float quire_session_offset(EbSession *session) {
    return eb_plain_session_offset(session);
}

float quire_session_content_height(EbSession *session) {
    return eb_plain_session_content_height(session);
}

float quire_session_viewport_height(EbSession *session) {
    return eb_plain_session_viewport_height(session);
}

EbSessionFrame *quire_session_frame(EbSession *session, EbEngine *engine,
                                    bool skip_images) {
    return eb_plain_session_frame(session, engine, skip_images);
}

EbSessionFrame *quire_session_frame_at(EbSession *session, EbEngine *engine,
                                        float offset, bool skip_images) {
    return eb_plain_session_frame_at(session, engine, offset, skip_images);
}

void quire_session_frame_free(EbSessionFrame *frame) {
    eb_plain_session_frame_free(frame);
}

float quire_session_frame_offset(EbSessionFrame *frame) {
    return frame != NULL ? frame->offset : 0.0f;
}

float quire_session_frame_content_height(EbSessionFrame *frame) {
    return frame != NULL ? frame->content_height : 0.0f;
}

float quire_session_frame_viewport_height(EbSessionFrame *frame) {
    return frame != NULL ? frame->viewport_height : 0.0f;
}

uint64_t quire_session_frame_generation(EbSessionFrame *frame) {
    return frame != NULL ? frame->generation : 0;
}

uint64_t quire_session_frame_revision(EbSessionFrame *frame) {
    return frame != NULL ? frame->revision : 0;
}

uint32_t quire_session_frame_tile_count(EbSessionFrame *frame) {
    return frame != NULL ? frame->tile_count : 0;
}

QuireSessionTile quire_session_tile(EbSessionFrame *frame, uint32_t index) {
    QuireSessionTile out = {0, 0, 0, 0, 0, 0, 0, 0};
    if (frame == NULL || index >= frame->tile_count || frame->tiles == NULL) {
        return out;
    }
    const EbSessionTile *tile = &frame->tiles[index];
    out.key = tile->key;
    out.spine = tile->spine;
    out.width = tile->width;
    out.height = tile->height;
    out.y = tile->y;
    out.top = tile->top;
    out.points_height = tile->points_height;
    out.len = (int64_t)tile->len;
    return out;
}

// Copies one tile's pixels into an Asuka `bytes` buffer. The buffer is the
// caller's; this only writes, never allocates.
int32_t quire_session_tile_copy(EbSessionFrame *frame, uint32_t index,
                                uint8_t *dest, size_t capacity) {
    if (frame == NULL || index >= frame->tile_count || frame->tiles == NULL ||
        dest == NULL) {
        return -1;
    }
    const EbSessionTile *tile = &frame->tiles[index];
    if (tile->len > capacity || tile->rgba == NULL) {
        return -2;
    }
    memcpy(dest, tile->rgba, tile->len);
    return 0;
}

float quire_session_chapter_top(EbSession *session, uint32_t spine) {
    return eb_plain_session_chapter_top(session, spine);
}

float quire_session_chapter_height(EbSession *session, uint32_t spine) {
    return eb_plain_session_chapter_height(session, spine);
}

uint32_t quire_session_last_spine(EbSession *session) {
    return eb_plain_session_last_spine(session);
}

int32_t quire_session_content_changed(EbSession *session, EbEngine *engine) {
    return eb_plain_session_content_changed(session, engine);
}

int32_t quire_view_page_into(EbEngine *engine, uint32_t spine, uint32_t page,
                             float scale, uint32_t ink, uint32_t paper,
                             bool bold, uint8_t *dest, size_t capacity) {
    uint32_t width = 0, height = 0;
    return eb_plain_view_page_into(engine, spine, page, scale, ink, paper, bold,
                                   dest, capacity, &width, &height);
}

typedef struct {
    int32_t ok;
    uint32_t width;
    uint32_t height;
} QuirePagePixels;

QuirePagePixels quire_view_page_size(EbEngine *engine, uint32_t spine,
                                     uint32_t page, float scale) {
    EbPagePixels p = eb_plain_view_page_size(engine, spine, page, scale);
    QuirePagePixels out = {p.ok, p.width, p.height};
    return out;
}
