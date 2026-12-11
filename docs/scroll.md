# 滚动列：现在的实现

状态：**已实施。** 列在引擎里（`ViewSession`），应用只留滚动位置、手势和壳。

## 一条模型

阅读只有一个窗口会话（`engine.Session`）：位置是 `(spine, y)`，章 + 章内
坐标。分页和滚动不是两种排版：

- **页**：引擎在章内流上切好的页（`view_page_count` / `view_page_info`）。
  页的像素由 `viewPageData` 直接写进 `bytes`，不落盘。
- **滚动列**：会话挂载读者附近的章、实测高度、把章摞成列。应用不再持有
  `mounted` / `chapterTop` / `resetColumn` 那一套表。

两种模式问的是同一套 `view_hit` / `view_link_at` / `view_selection`；选区和
高亮的矩形都是章内流坐标（页减页顶，带子减带子起点）。

## 谁做什么

| | 引擎（`ebook-reader`） | 应用（`reader.asuka`） |
|---|---|---|
| 列 | 挂哪些章、章顶、章高、总高 | 只拿 `frame.content_height` |
| 位置 | `(spine, y)`、扩列时的偏移校正 | 写 `scrollAt`、把 `frame.offset` 设回 Scroll |
| 像素 | 帧缓存、瓦片、主题/字号/正文失效 | 按 `tile.top` 摆 `BookPage` |
| 文件 | 只保留高度索引和图片 | 不再有页/带子文件、`.part`、清理 |

## 应用侧现在守的

1. **`on scroll` 不问引擎。** 只写 `scrollAt`、一个 task 用的 tick，然后看一眼
   手指离窗口边还有多远。树里的那一窗（`tiles`，`windowTop`…`windowBottom`）
   就是整条列的一段，原生 Scroll 在它里面移动已有纹理——手指每跨一块应用
   什么都不做。走到窗口边才让 task 长一屏，引擎锁不在手指这一帧里等。
2. **帧是快照。** `frame.generation` 只增；晚到的旧帧不能盖回新帧。
3. **带子的视图身份和像素版本分开。** 视图按「章:起点:高」命名，
   `skip_images` 不参与，所以先字后图换的是同一块视图里的图，不重建视图；
   引擎的 `revision` 变了（主题、字号、视口、正文）才重新拷像素，旧像素不
   留给新版本。已经在屏上的完整版不会被只画字的帧降级。
4. **向上扩列时把增量加回 Scroll。** 会话加了一章，`frame.offset` 比请求的
   大；应用把这个差值加到**手指当前的位置**上，而不是回到发起请求时的偏
   移。滚动命令和新的内容高度在同一个 flush 里发出（`scrollTo` 在帧之后
   执行），屏幕上的字不动，也不会把手势往回拽。
5. **先字后图。** 有图片的书，手在动时要 `skip_images` 帧；停下 120ms 再要
   完整帧。两块在会话缓存里分开，互不覆盖。没有图片的书（`capabilities.images`
   为假）不做两版：两版像素一样，只画完整版，免得每块解码两次。

## 坐标

`scrollAt` 是原生 Scroll 的 y。列的内容是
`scrollTopPad + columnHeight + pageMargins.bottom`；`contentY()` 是
`scrollAt - scrollTopPad`，交给会话。会话的 `frame.offset` 是列坐标，应用
再加回 `scrollTopPad` 设给 Scroll。

页内坐标 = 章内 y − 页顶；带子内坐标 = 章内 y − 带子起点。没有第三套。

## 预取：手指还没到，像素已经在了

滚动这块的工作分成了两段：

- **手在动。** 原生 Scroll 移动树里已有的 `BookPage`。`on scroll` 只写
  `scrollAt` 和一个 tick（task 的防抖键），应用不碰引擎、不拷像素。
- **手指快到窗口边（还有 3/4 屏）。** 一个 task 调
  `engine.sessionFrameAt(offset)` —— 引擎的 `ViewSession::frame_at` / C ABI
  `eb_plain_session_frame_at`：画一眼**手指还没到的地方**，写进同一份会话
  缓存，**不动会话的位置**。应用把这一屏的瓦片一次拷进 `tiles`，窗口长长一
  屏。一次长一屏半，摊到每块约 187 µs，跟在手指后面一屏半跑。

挂着新的章也走这条路：`frame_at` 的 `ensure` 会把章挂上、量出来，列在
task 里变长；`sessionChapterTop` 的差值同时加到树里的 top 和 `scrollAt`
上，屏幕上的字不动。

## 性能

`scroll_bench_test.asuka` 量这条路（release、linux x64、390×844 @2x、256pt
一块）：`asuka test --bench --run scroll:`。

| | 改之前（每块一帧） | 现在 |
|---|---|---|
| 手指跨一块（关键路径） | 约 635 µs | 约 0.003 µs（写 var + 两个比较） |
| 长一屏窗口（每 6 块一次） | — | 约 1.12 ms，摊到每块约 187 µs |
| 其中整帧像素拷贝 | 约 90 µs / 块 | 约 90 µs / 块（批量） |
| 从目录跳到没排过的章（开列 + 首帧） | 632 µs | 632 µs |
| 一帧末尾的位置查询 | 0.1 µs | 0.1 µs（改到长窗和停下时问） |

改之前每跨一块都要当场栅格（约 500 µs）再拷出去；现在栅格只在窗口长的时候
成批做，`frame_at` 还会提前把下一屏画进缓存，所以长窗那一趟大多是命中。
关键路径上从 635 µs 到几纳秒，是三个数量级；总 CPU 从 635 µs/块 降到约
187 µs/块，因为帧装配和按 key 扫从每块一次变成每屏一次。

## 还没做：零拷贝

`frameTileBytes` 的 90 µs / 块是把引擎缓存里的像素拷进 Asuka 的 `bytes`。
要让这块也归零，瓦片句柄得穿过 `BookPage` 到原生纹理（Apple 的
`CGDataProvider`、Linux 的 `GdkMemoryTexture` 都能直接包引擎内存；Android
`Bitmap` 和 Web 的 `ImageData` 仍是拷）。这是每个平台一份的视图工作，引擎
这边已经把帧的像素包在 `Arc` 里，加一个 retain/release 句柄就够。
