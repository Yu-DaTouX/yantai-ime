# 本地表情包：语义联想、候选面板与管理（设计稿）

状态：设计稿，未实现。调研依据见文末。

## 1. 目标与原则

- 对**用户自己的本地表情包**做语义联想；商业输入法只联想自家云端图库，本地图最多「收藏」，这是空白。
- **全部本地**：图片、标签、使用记录都不出本机。云端看图模型只在用户显式开启后用于导入时打标签。
- **人说了算**：模型只出初稿；排序最终由用户的确认和使用决定（PerSRV 的结论：通用看图模型抓不住表情包语义，历史查询词是最强信号）。
- **不打扰打字**：不往候选里塞图；按快捷键才展开面板，打字热路径上不跑模型。

## 2. 交互

### 2.1 表情面板

- 触发：输入中（有候选窗时）按 `Ctrl+Shift+B`（可在设置里改；`Ctrl+Shift+E` 已被英文候选占用，`Ctrl+Shift+Z` 是百度的面板键）。再按一次或 `Esc` 收起。
- 位置：贴在候选窗正下方，宽度与候选窗相同（最小 360 逻辑像素），高度约为候选窗的两倍；随 DPI 与皮肤缩放；靠近屏幕底边时翻到候选窗上方。
- 布局：
  - 顶行：当前匹配词（如「我的呢」）、筛选页签 `匹配 / 最近 / 收藏 / 全部`、页码。
  - 主行：一排编号缩略图（1–8），GIF 显示首帧。
- 键盘：`1–8` 选中上屏；`←/→`、`PageUp/PageDown` 翻页；`Tab` 切页签；面板打开时继续打字母变成在面板内按拼音或首字母搜索标签，`Backspace` 回退。鼠标点击同样可用，右键菜单有「编辑标签」「这个词别再出这张」「收藏」。
- 匹配词取当前首选候选，用分词后的**最后一个词**去匹配（借鉴腾讯专利 CN110162191A），不对整句做语义分析。

### 2.2 候选窗提示

- 当前首选候选能匹配到本地表情时，候选卡片里显示一个小笑脸（Direct2D 画的圆脸，颜色跟随皮肤的次要文字色）。
- 位置：有英文行时贴在那行右端、「Ctrl+↵」的右边；没有英文行（英文候选关闭或无释义）时放在候选行最右边。图标约等于 hint 的字高，测量为 0，不新增一行、不改变卡片高度；没有空位时宁可不显示，也不压住文字。
- 命中查询在 MixedCandidates 的后台线程做：对首选候选的最后一个词调 `StickerLibrary::Query(term, 8)`，只把命中数（和前几张 id）带回任务线程；`stickers.enabled` 关闭或库没打开时不查，也不阻塞打字线程。
- 点击笑脸等同按 `Ctrl+Shift+B`：在 Server 窗口线程上打开表情面板。
- 候选窗显示且有命中时，按 `Ctrl+Shift+Q`（`[keybindings] sticker_quick_send`，空串关闭）直接把相关度第一张上屏，效果与面板里按 1 相同（记 pick、清空组合）；没有命中时按键什么都不做，也不清组合。

### 2.3 悬浮工具栏

- 新增「表情」按钮，点击打开设置窗口的「表情包」页。
- 设置里加 `floating_toolbar_stickers` 开关，关掉后工具栏不显示这个按钮，做法与现有工具栏按钮一致。

### 2.4 设置页「表情包」

- 总开关、上屏后恢复剪贴板，以及「打开表情面板」「快速发送第一张」两个快捷键编辑器。
- 包列表：导入（文件夹、zip、拖放、粘贴剪贴板里的图片）、启用/停用、排序、删除。
- 网格浏览：标签用颜色区分来源；单张编辑标签、emoji、收藏；按标签、来源、「待确认」筛选。
- 「待确认」队列：一屏显示一组图，每个自动标签点一下确认、叉一下删除，也可以整组确认。
- 自动标注：OCR（本地）和看图模型（可选，默认关）两个按钮，带进度显示，可中途取消。
- 统计：使用最多的表情、从未用过的表情。

## 3. 数据

- 图片复制到 `<数据目录>\stickers\<包>\`，源文件不动；按 sha256 去重。
- 导入时自动裁边：去掉手机截图的状态栏和纯色边框，只保留中间的表情，否则 OCR 会把「9:30」「返回」也识别成标签。
- `stickers.db`（SQLite）：

| 表 | 字段 |
|---|---|
| `pack` | id、name、dir、enabled、sort |
| `sticker` | id、pack_id、file、sha256、w、h、animated、favorite、created_at、last_used_at、use_count |
| `tag` | sticker_id、text、pinyin、initials、source(`manual/pack/ocr/emoji/ai_scene/ai_emotion/look/learned`)、confirmed、weight |
| `usage` | term、sticker_id、picks、impressions、blocked、last_at |

- 包格式：包目录下可放一份 `tags.toml`，每张图写 emoji 和关键词（借鉴 Telegram 的贴纸集），分享表情包时标签随包一起带走。

## 4. 标签体系

| 来源 | 例子 | 基础权重 | 说明 |
|---|---|---|---|
| manual 手工 | 离谱 | 1.0 | 最终依据 |
| learned 学到的 | 用户在「绝了」下选过它 | 见第 5 节 | 来自使用 |
| ocr / pack 图中原文、包自带 | 我的呢？ | 0.8 | 客观，基本不会错 |
| emoji 桥 | 😅 | 0.6 | 用 `others.db` 的 `emoji_pinyin`（约 1.1 万个拼音键）把同一个 emoji 下的一组近义词都接上 |
| ai_scene 模型推测的场景 | 我也要、分我点 | 0.4（确认后 0.9） | 问法是「别人说什么时你会回这张」 |
| ai_emotion 模型推测的情绪 | 委屈、尴尬 | 0.25（确认后 0.6） | |
| look 外观 | 粉发、熊猫头 | 只用于面板搜索 | 不参与打字联想 |

自动标注流水线（只在导入或手动触发时运行，在后台线程执行）：

1. 裁边，然后 OCR。本机 Windows OCR 只有中文和英文；实测花体字、手写字和小字基本识别不出，所以 OCR 只作补充。
2. 看图模型（可选）：一次输出三栏 JSON，`text`（图中原文）、`scenes`（别人说什么时会回这张）、`emotions`。提示词里要求注意汗滴、怒气符号等网络表情符号，并附上用户已手工标好的 10–20 张作为示例，让模型模仿用户的用词。谐音梗是已知弱项（PunMemeCN），不指望模型能处理。
3. 结果写入为 `confirmed=0`。**没有图中原文的图**默认进「待确认」队列，因为它的标签全靠推测。

## 5. 联想与排序

查询词 q = 首选候选的最后一个词（同时生成它的拼音）。召回：

- 标签精确命中，`match=1.0`
- 拼音或首字母命中，或 emoji 桥命中，`match=0.7`
- 前缀命中（至少两个字），`match=0.5`

打分：

```
score = max(tag_weight × match)
      + 0.5 × log2(1 + picks(q, s))          # 在这个词下被选中的次数
      + 0.1 × recency(s) + 0.05 × favorite(s)
      − penalty                               # impressions ≥ 5 且 picks = 0 时逐步加大
blocked(q, s) → 直接排除
```

学习规则：

- 在面板里选中一张图，`picks(q, s) += 1`。连续三次在同一个词下选中同一张，把 q 写成它的 `learned` 标签。
- 一张图排进前三，但用户选了别的，`impressions += 1`。
- 右键「这个词别再出这张」，写入 `blocked`。

冷启动、面板「最近」页签：按 `last_used_at`、`use_count` 排序。

性能：标签和拼音常驻内存索引（几千张图规模），查询放在 MixedCandidates 的后台线程，与 emoji、颜文字一起处理；缩略图用 WIC 解码成 64px，放进 LRU 缓存。

## 6. 上屏

TSF 只能插入文本，所以走剪贴板：

1. Server 备份当前剪贴板，然后同时写入 `CF_HDROP`（文件，GIF 能保留动画）、`PNG`、`CF_DIBV5`，并加上 `ExcludeClipboardContentFromMonitorProcessing`，让 Windows 剪贴板历史和我们自己的剪贴板历史都不记录这一次。
2. 通过新增的 opcode 通知 TSF DLL：DLL 结束组合后，在宿主进程内执行 `SendInput(Ctrl+V)`。由 DLL 发送是因为它和目标窗口在同一个完整性级别，不会被 UIPI 拦截。
3. 约 500ms 后恢复原剪贴板。
4. 目标是纯文本框（无法粘贴图片）时，在候选窗位置显示一行提示「此处不支持图片，已复制到剪贴板」，此时不恢复原剪贴板。

不同应用认哪种剪贴板格式（微信 PC、QQ NT、TG、浏览器、Office）要逐个上真机测试，测出来以后按应用调整格式顺序。

## 7. 代码落点

| 位置 | 内容 |
|---|---|
| `server/src/stickers/` | 库与索引、导入（裁边、去重）、打分、学习、自动标注任务 |
| `server/src/window/sticker_panel_presenter.*` | 面板的 HWND、定位、DPI、绘制、按键 |
| `ui/` | 通用的位图/缩略图网格控件（不含业务逻辑，遵守边界检查） |
| `engine/contracts/windows_ipc.h` | 新增 `PasteSticker` opcode（Server → DLL） |
| `windows/` | 处理 `PasteSticker`：结束组合后 SendInput |
| `server/src/settings/native/native_page_stickers.*` | 管理页 |
| 配置 | 见第 8 节，同步更新出厂模板、`server/assets/config/config.toml` 和 `settings_app.cpp` 两处映射 |

## 8. 配置项

```toml
[stickers]
enabled = true
restore_clipboard = true
auto_tag_ocr = true            # 导入时自动 OCR
vlm_provider = ""              # "" 关闭 / "openai-compatible" / "local"
vlm_endpoint = ""
vlm_model = ""
[keybindings]
sticker_panel = "Ctrl+Shift+B"         # 打开 / 关闭表情面板
sticker_quick_send = "Ctrl+Shift+KeyQ" # 快速发送第一张；空字符串关闭
[general]
floating_toolbar_stickers = true
```

看图模型的 API Key 不写进 config.toml，存在 Windows 凭据管理器里。

## 9. 分期与验收

| 期 | 内容 | 验收 |
|---|---|---|
| P1 | 存储、导入（含裁边、去重）、手工标签与 emoji、面板与快捷键、剪贴板上屏、工具栏按钮与开关、管理页、使用学习、候选窗笑脸与快速回复 | 导入附件 32 张后，手工标 5 个标签即可在面板中命中并粘贴进微信 PC；学习规则有单元测试；配置升级测试通过 |
| P2 | OCR 自动标注、「待确认」队列、`tags.toml` 读写 | 图2类大字图能自动得到原文标签 |
| P3 | 看图模型打标签（少样本示例） | 手工标注 20 张后，对其余图的标签采纳率可统计 |
| P4 | 中文 CLIP 本地向量检索，只在标签无命中时兜底 | 不影响打字延迟 |

## 10. 不做的事

- 不往候选列表里直接插图片，不在打字时调用任何模型。
- 不内置第三方表情包（ChineseBQB 等版权来源不清），只支持用户自己导入。
- 不上传用户的输入内容。

## 调研依据

- 搜狗：算法备案（召回 → 点击率预估 → 策略层）；专利 CN104076944A、CN104933113B（从聊天语料挖标签，输入文本情感分类）。
- 腾讯：专利 CN110162191A（只取最后一个词，语义向量与标签算相似度，用用户历史输入训练）。
- 微信键盘、华为小艺：入口候选「😊+词」，点击后打开推荐页；只对短语触发。
- 百度 PC：`Ctrl+Shift+Z` 表情面板，有关键词联想。
- Telegram：每张贴纸带 emoji 和关键词，按 emoji 联想贴纸。
- meme-search（看图模型描述 + 向量检索 + 手工编辑 + 标签）、sticker_retort（中文 CLIP + FAISS + 剪贴板模拟粘贴到微信）、Quicker 表情动作（本地文件夹 + 拼音首字母搜索）。
- PerSRV（WWW'25）、PunMemeCN（EMNLP'25）、CARE（arXiv 2611.23005）。
