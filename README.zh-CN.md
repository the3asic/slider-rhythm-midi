# Slider Rhythm MIDI

[English](README.md) · [上游兼容与参数冻结说明](docs/UPSTREAM_COMPATIBILITY_MIGRATION.md)

由 **Slider Rhythm Lab** 维护。

Slider Rhythm MIDI 是一款面向现场演奏与编曲的 MIDI 鼓音序器，支持 AU MIDI FX 与 VST3。每条轨道通过三区推子在静音/直通与 12 个节奏槽（含 3 个过门）之间实时切换，支持分频、全局与分轨摇摆、多分区演出宏与 1–64 步进网格编辑。插件本身只输出和路由 MIDI，需配合鼓音源或采样器发声。

## 下载 3asic版

**v0.2.0-alpha.1 · 3asic版** 整合了 [the3asic](https://github.com/the3asic) 贡献的 [PR #1](https://github.com/zengyug-web/slider-rhythm-midi/pull/1)、[PR #2](https://github.com/zengyug-web/slider-rhythm-midi/pull/2) 和 [PR #3](https://github.com/zengyug-web/slider-rhythm-midi/pull/3)，包含实时处理与工程保存改进、演奏功能和全新深浅色界面。代号用于致谢贡献者；插件名称与标识继续保持 Slider Rhythm MIDI，方便旧工程找到插件。

在 [3asic版发布页](https://github.com/zengyug-web/slider-rhythm-midi/releases/tag/v0.2.0-alpha.1) 下载编译好的 **macOS Apple Silicon AU + VST3** 或 **Windows x64 VST3** ZIP。退出宿主，解压后将完整插件文件夹复制到：

- macOS AU：`~/Library/Audio/Plug-Ins/Components/`
- macOS VST3：`~/Library/Audio/Plug-Ins/VST3/`
- Windows VST3：`C:\Program Files\Common Files\VST3\`

重启宿主，必要时重新扫描。安装包包含中英文说明与源码提交编号。Mac 为临时签名、未经 Apple 公证；Windows 未签名。Windows 的实际宿主 MIDI 路由与录音仍需要测试。

**升级提示：** 先备份 DAW 工程。插件会迁移旧工程保存的状态，但本版采用三区推子和全局 Swing 的自动化参数规则，旧预览版的宿主自动化曲线不保证含义完全一致。请保留旧版供已有作品使用。新版以 `BYPASS` 取代原来的 `LIVE GENERATE` / `PLAY RECORDED MIDI` 切换。

## 核心特性

- **扁平多轨界面（暗色 / 亮色主题，不截获宿主键盘）**
  - 每条轨道垂直排布直接点击的 `NOTE`（左键打开 4×4 鼓垫 / 双八度琴键选音面板，竖直拖动快速切音，右键直接输入）与 `CH`（左键打开通道 1–16 菜单）、多分区演出宏（`EDIT MACRO`）、三区推子与点阵槽位屏（点击打开 `SLOT MAP`）、5 段分频（`1/3`、`1/2`、`1×`、`2×`、`3×`）、力度/调制/摇摆（`VEL` / `MOD` / `DEPTH` / `SWG`）、扁平化单层鼓组节奏菜单、2×3 门长/循环/哑音组/力度缩放区（`GATE` / `LOOP` / `CHOKE` / `VEL %` / `HUMAN` / `DELAY`），以及水平从左到右力度条步进网格；全界面不抢键盘焦点，保证 DAW 空格走带始终可用。
  - `860×540` 紧凑视图零滚动条显示 4 轨，`1122×804` 零滚动条显示 5 轨，支持 `75% / 85% / 100% / 125%` 缩放与防 Dock 遮挡窗口适配。
- **三区推子、槽位总览与分轨实时 MIDI 路由**
  - 每轨独立设置有效节奏区数量（`1..12`，在 `SLOT MAP` 中按推子上下方向排布并支持试听、步进换节奏、上下调序、增删槽位与清空）、顶部端区（`THRU` / `MUTE` / `OFF`）、中区（`SEQ` / `SEQ+IN`）与底部 `0` 区（`MUTE` / `THRU` / `OFF`），顶栏提供未映射音符直通开关（`OTHER: THRU` / `OTHER: MUTE`），齿轮设置提供输入通道匹配（`AUTO` / `OMNI` / `STRICT`）与滚轮／触控板控制。
- **单极多分区演出宏与全局摇摆**
  - 全局摇摆 `Global Swing`（`-100%` 提前拉扯至 `+100%` 延后摇摆，支持 `16TH` / `8TH` 基准网格）搭配各轨 `SWG%` 深度。
  - 每轨单极 `0–100%` 演出宏支持 1–8 个自定义区间（可设死区），并支持拖拽直接绑定到本轨 `VEL`、`DEPTH`、`SWG`、`GATE`、`LOOP`、`RATE`、`VEL %` 或 `SLOT`。
- **MIDI Learn 与可视化绑定管理（`LEARN` / `MIDI MAP`）**
  - 点击顶部 `LEARN`，点击目标控件并转动硬件 CC 或按下打击垫即可绑定（点击顶部橙色学习横幅或 `CANCEL` 可退出）。
  - 点击 `MIDI MAP` 查看所有活跃绑定，可逐项解绑或一键清空（支持撤销），并独立开关 `PADS: ON/OFF`（是否响应已绑定的打击垫）、`LEARN NOTES: ON/OFF`（学习时是否接收音符）以及 `BTN MODE: TGL/HLD`（切换/按住模式）。
- **内置撤销重做与非破坏轨道管理**
  - 顶部 `UNDO` / `REDO` 覆盖步进涂抹、`CLR Sxx` 清空、节拍/轨道库加载、轨道复制/排序/删除及清空绑定。
  - `MIDI 4 BARS` 支持拖出 `.mid` 片段（1/2/4/8 小节，全可听轨或仅当前聚焦轨，可选对齐宿主循环起点相位）。
- **鼓组映射预设与工程召回**
  - 内置 GM、XLN Addictive Drums 2 Standard（12 轨，Sidestick 音符 42 / Flexi 1 音符 47）、XLN XO（8 槽）、Ableton Drum Rack（16 轨）以及自定义映射库、轨道库与单槽节拍预设。
  - 首个正式版本冻结 145 个 AU/VST3 宿主自动化参数并自动迁移旧版 `v1`–`v4` 工程，详见 [docs/UPSTREAM_COMPATIBILITY_MIGRATION.md](docs/UPSTREAM_COMPATIBILITY_MIGRATION.md)。

## 快速上手

### Logic Pro（AU MIDI FX）
1. 创建软件乐器轨并加载鼓音源（如 Drum Machine Designer、Ultrabeat、AD2）。
2. 在鼓音源上方的 **MIDI FX** 插槽加载 **Slider Rhythm MIDI**。
3. 保持 `BYPASS` 关闭并启动播放（默认通道 10，音符 36、38、42、46；可在顶部选择鼓组映射，或直接在轨道列点击 `NOTE`/`CH` 调整）。
4. 录制 MIDI 时，在 MIDI FX 插槽菜单启用 `Record MIDI to Track Here`，或直接拖动右上角 `MIDI 4 BARS` 到轨道。
5. 回放录好的片段前打开 `BYPASS`，让输入 MIDI 直接通过并避免重复触发。

### Ableton Live（VST3）
1. 在第一条 MIDI 轨加载 **Slider Rhythm MIDI**（VST3）。
2. 在第二条 MIDI 轨加载 Drum Rack 或其他鼓乐器，将 `MIDI From` 上方设为第一条轨、下方设为 `Slider Rhythm MIDI`，Monitor 设为 `In`。
3. 保持 `BYPASS` 关闭并启动播放。默认的 `AUTO` 通道匹配会自动把 Live 的通道 1 实时输入对应到各鼓轨。

## 从源码构建与测试

需要 CMake 3.22+、C++20 编译器（macOS Xcode / Windows Visual Studio 2022）以及 JUCE 9.0.2（未传 `-DJUCE_DIR` 时会自动拉取锁定提交 `72782788ce18c2d4d760b28e0921d6ffc6431102`）。

```sh
cmake --preset upstream
cmake --build --preset upstream --parallel
ctest --preset upstream --output-on-failure
```

安装路径：
- **macOS AU**：复制 `.component` 至 `~/Library/Audio/Plug-Ins/Components/`，终端运行 `auval -v aumi SlrM Slrh` 校验。
- **macOS VST3**：复制 `.vst3` 至 `~/Library/Audio/Plug-Ins/VST3/`。
- **Windows x64 VST3**：复制 `Slider Rhythm MIDI.vst3` 至 `C:\Program Files\Common Files\VST3\`。

## 许可证与第三方声明

项目采用 **AGPL-3.0-only** 许可证（[LICENSE](LICENSE)）。第三方声明见 [THIRD-PARTY-NOTICES.txt](THIRD-PARTY-NOTICES.txt)，内嵌字体为 **Geist**（SIL OFL 1.1，[Assets/Fonts/Geist-OFL.txt](Assets/Fonts/Geist-OFL.txt)）与 **Spleen**（BSD 2-Clause，[Assets/Fonts/Spleen-BSD2.txt](Assets/Fonts/Spleen-BSD2.txt)）。
