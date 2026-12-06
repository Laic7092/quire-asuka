# 滚动列：现在的实现

状态：**已实施。** 早期那份「方向记录」里的路线 A 落地了，这一页只记现在
守的不变量，以及为什么这些 bug 不会再来。

## 一条模型

阅读页只有一个引擎会话（`engine.beginView`）：位置是 `(spine, y)`，章 +
章内坐标。分页和滚动不是两种排版：

- **页**：引擎在章内流上切好的页（`view_page_count` / `view_page_info` /
  `view_page_raw`）。页顶就是 `EbPageInfo.start`。
- **滚动列**：宿主把**量过的**章按顺序摞起来。每章挂上来时先 `view_chapter`
  量高，章顶此后不动。

两种模式问的是同一套 `view_hit` / `view_link_at` / `view_selection`；选区和
高亮的矩形都是章内流坐标（页减页顶，带子减带子起点）。

## 不变量

1. **挂载期间，章顶和章高都是终值。** 名字 = 章 + 章内偏移 + 高；量了别的
   章不会给这一块改名。所以「同名不同内容」不可能发生。
2. **扩列只发生在视口外。** 往下加章，内容长在视口下方；往上加章，同一帧
   把 `scrollAt` 加上新章高（`mountPrev`），屏幕上的字不动。
3. **跳转到远处就重开一列。** 目录、书签、搜索命中落在未挂载的章时，列从
   那一章重新开始（`resetColumn`），不需要把中间所有章都排一遍；往回读时
   一章一章往上补。
4. **`on scroll` 不问引擎。** 每帧只写 `scrollAt`、换窗口；章号/百分比由
   task 算（宿主的章表 + `view_progress`）。画带子的锁不在这一帧里等。
5. **带子先字后图。** `renderBand(skipImages)` 几毫秒上屏，停下后再画完整
   版换在同一块位置；完整版落盘后文字版删掉。

## 坐标

`scrollAt` 是滚动列的 y（content coordinates）。列的内容是
`scrollTopPad + columnHeight + pageMargins.bottom`，所以最大偏移是
`columnHeight - contentHeight`：页顶留白在内容的第一段，滚到最上面才看得见，
打开时正文落在留白下面。

页内坐标 = 章内 y − 页顶；带子内坐标 = 章内 y − 带子起点。没有第三套。
