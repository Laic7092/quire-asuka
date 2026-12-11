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

1. **`on scroll` 不问引擎。** 只写 `scrollAt`；跨过一块（`windowBucket`）才
   让 task 去要新帧。引擎锁不在手指这一帧里等。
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
