# 本机语音模型共享目录（格式 1）

砚（Inkstone）的 `voice-input` 插件和本输入法都在本机做语音转写，用同一批 GGUF 模型。模型动辄几百 MB，两边各下一份既浪费磁盘也浪费流量，所以约定一个共享目录：谁先下载，另一边直接用。

本文是这份约定的正式文本，两边的实现都以它为准。砚这一侧的实现在 `pi-desktop` 仓库的 `integrations/voice-input/shared-models.mjs`；本输入法这一侧在 `server/src/speech/`，`recognition.cpp` 负责定位目录、校验模型和补写 holders 记录，`panel.cpp` 负责听写浮条与上屏。

## 位置

```
%LOCALAPPDATA%\yan-speech\
```

环境变量 `YAN_SPEECH_DIR` 非空时改用它指向的目录，只用于测试和手动验证，不要拿真实用户目录做实验。

## 布局

```
yan-speech\
  speech-store.json              {"format": 1}
  models\
    SenseVoiceSmall-Q8_0.gguf    模型文件，文件名即上游发布的文件名
    SenseVoiceSmall-Q8_0.gguf.json   模型说明（sidecar）
  holders\
    inkstone.json                砚在用哪些模型
    yantai-ime.json              输入法在用哪些模型
```

### speech-store.json

只有一个字段 `format`，当前为 `1`。目录不存在或这个文件不存在时，第一个写入方创建它。读到不认识的 `format` 时**整个目录只读**：不写入、不删除，提示用户升级。

### 模型说明 `<文件名>.json`

```json
{
  "format": 1,
  "id": "sensevoice-small",
  "name": "SenseVoice Small",
  "file": "SenseVoiceSmall-Q8_0.gguf",
  "bytes": 252684608,
  "sha256": "6c759ee4…",
  "family": "sensevoice",
  "languages": ["zh", "yue", "en", "ja", "ko"],
  "license": "FunASR Model License 1.1",
  "source": { "repo": "handy-computer/SenseVoiceSmall-gguf", "revision": "4a08b8e9…", "url": "https://huggingface.co/…" }
}
```

读取方必须认识 `file`、`bytes`、`sha256`，其余字段用于展示，不认识的字段忽略并原样保留。

### holders\\<应用>.json

```json
{ "format": 1, "app": "inkstone", "models": ["SenseVoiceSmall-Q8_0.gguf"] }
```

每个程序**只写自己的那一份**，记录自己在用哪些模型文件。应用 ID：砚是 `inkstone`，本输入法是 `yantai-ime`。目录里没有多方同时改写的公共索引，因此不需要跨进程锁。

本输入法不提供下载入口：模型由砚下载，它只校验已有文件，并把用到的模型补进自己的 holders 记录。

## 写入规则

1. 下载到 `models\<文件名>.<随机串>.part`，边下边算 SHA-256；大小或摘要与预期不符就删掉临时文件，不落盘。
2. 校验通过后，如果 `models\<文件名>` 已经存在且大小正确（另一方先下完了），删掉自己的临时文件，用现成的；否则把临时文件重命名为正式文件名。正式文件一经落盘**不再改写**。
3. 模型说明不存在时写入；写法是先写 `<路径>.<随机串>.tmp` 再重命名，避免读到半截 JSON。
4. 把文件名加进自己的 `holders\<应用>.json`（同样先写临时文件再重命名）。
5. 只有自己用过、下载过的模型才写进自己的 holders；看到目录里已有的模型并开始使用时，也要补上这一条。

## 读取规则

- 判断模型可用：正式文件存在，且大小等于模型说明里的 `bytes`（没有模型说明时，用自己内置目录里的大小）。首次加载前是否再算一遍 SHA-256 由各自决定；砚只在下载时校验。
- 忽略 `*.part`、`*.tmp` 以及不认识的文件。

## 删除规则

1. 从自己的 `holders\<应用>.json` 里移除这个文件名。
2. 再读一遍其他所有 holders；**没有任何一方还列着它**时，才删模型文件和它的模型说明。还有别人在用时只移除自己的记录，界面上告诉用户「另一个程序还在用，文件保留」。
3. 修改时间超过 24 小时的 `*.part` / `*.tmp` 是中断留下的，任何一方都可以清理。

## 运行时不共享

模型共享，推理库各带各的。砚从 npm 下载 transcribe.cpp 0.6.0（Windows x64，CPU + Vulkan），放在砚自己的数据目录；输入法取同一个 npm 包里的 CPU 版 DLL，随安装包放在 `server/speech/`，通过 `transcribe.dll` 的 C API 识别。下表模型已验证能被 transcribe.cpp 0.4.1 和 0.6.0 加载。

## 已收录模型

| id | 文件 | 大小（字节） | SHA-256 | 来源（repo @ revision） | 许可 |
|---|---|---|---|---|---|
| `sensevoice-small` | `SenseVoiceSmall-Q8_0.gguf` | 252684608 | `6c759ee4c9748c9b3f7a5a60ca74f0f7e685fb9d45d1378fce7cfd62f59adf29` | `handy-computer/SenseVoiceSmall-gguf` @ `4a08b8e900b38a977e32eb08d5d0697d6e72ba04` | FunASR Model License 1.1（须注明来源、保留模型名） |
| `qwen3-asr-0.6b` | `Qwen3-ASR-0.6B-Q8_0.gguf` | 850423456 | `f081b2d5e23bd669d92cc331d722a8a0681943b8e6f34b48996fd5c319b5acd8` | `handy-computer/Qwen3-ASR-0.6B-gguf` @ `e4e16599b900eb0cb36e524514756bb92eb092b7` | Apache-2.0 |

下载地址：`https://huggingface.co/<repo>/resolve/<revision>/<文件>`。新增模型时两边一起更新这张表和各自的内置目录。

## 实现参考（不属于约定）

- 输入是 16 kHz 单声道 float32 PCM。SenseVoice 单次最多 30 秒，长录音要在停顿处切段，再按顺序拼接结果；输入法的切段逻辑在 `server/src/speech/recognition.cpp` 的 `NextSlice`。
- 2026-12 在 FLEURS 中文 dev 集 60 句上实测（纯 CPU，去掉括注、数字统一写法后）：SenseVoice Small 字错率 6.0%，处理 1 秒音频约需 0.04 秒；Qwen3-ASR 0.6B 字错率 5.1%，约需 0.15 秒；whisper base 为 20.4%。
- SenseVoice 的英文偶尔出现重复字母（如 "electionction"），固定英文时宜换用其他模型。
- 预编译库要求 Microsoft Visual C++ 2015–2022 运行库 14.40 或更新版本，旧版本会在后端初始化时崩溃。
