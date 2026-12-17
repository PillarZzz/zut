<div align="center">

<img src="pics/icon.png" width="96" alt="zut icon">

# zut

**超轻量、极速响应的 Windows 截图、贴图、划词 OCR、长截图与原位翻译工具**

[![system](https://img.shields.io/badge/system-Windows%2010%20%2F%2011-3b82f6?style=flat-square)](#兼容性) [![arch](https://img.shields.io/badge/arch-x86__64%20(AVX2)-1677e5?style=flat-square)](#从源码构建) [![license](https://img.shields.io/badge/license-MIT-3b82f6?style=flat-square)](LICENSE)

[**核心增强特性**](#核心增强特性) | [快捷键](#常用快捷键) | [命令行](#命令行) | [从源码构建](#从源码构建) | [致谢与协议](#致谢与许可协议)

</div>

> [!NOTE]
> `zut` 是基于开源项目 [MrTangLuyao/sniplite](https://github.com/MrTangLuyao/sniplite)（MIT）的个人增强分支。在保留原版 Zig + C11 + x86-64/AVX2 极速轻量架构（单可执行文件 `< 1 MB`、零外部运行时依赖）的同时，深度补齐了日常高频的 **贴图直接划词复制、现代应用自动滚轮长截图、原位排版截图翻译、增强型窗口/元素智能捕获、截图自动隐边对齐** 以及 **可视化工具栏「功能选择」自定义与拖拽排序**。

---

## 核心增强特性

### 1. 贴图直接划词复制（PixPin 风格）
- 贴图置顶后离线识别文字布局，鼠标移到贴图文字上光标自动切换为 `I` 型文本选择光标。
- 直接拖拽划词高亮，按 `Ctrl+C` 即时复制选中文本，无需弹出额外 OCR 窗口。

### 2. 窗口自动滚动长截图
- 支持 `Shift+F2` 全局直接启动长截图，或 `F1` 框选区域后按 `Ctrl+L` 进入。
- 面向 Chrome / Edge / Electron / 微信 / PDF / Office 优化的自动滚轮推进与平滑动画等待；支持中途接管手动滚轮补帧。
- 抗噪拼接算法（SIMD 加速 + 固定页眉/页脚智能去重），避免悬浮导航栏、输入框、闪烁光标重复拼入长图。

### 3. 原位排版截图翻译
- 截图框选后一键将译文直接回填在原图对应文字位置，保持原版视觉布局。
- 结合 OCR 像素级墨迹框精修、图标/项目符号剥离、字高/笔划粗细估算（含 `Microsoft YaHei UI` 合成半粗 + `Segoe UI` 西文混排）与 3× 超采样抗锯齿渲染，兼顾深浅背景清晰度。
- 内置多套 OpenAI 兼容 API 模板（默认支持 DeepSeek 等），可在「首选项 → 翻译」中自定义接口地址、模型与 API Key（密钥仅存于本机 `zut.ini`，不写死在代码中）。

### 4. 更稳准的窗口与网页元素捕获
- **UIA 优先 + 4 边实边视觉卡片补全**：保留原生窗口/子控件与语义 UIA 树捕获，同时在网页卡片、画布与贴图上补足闭合视觉矩形识别。
- **Z 序前景遮挡防护**：自动过滤被上层窗口覆盖或横切的底层子元素，杜绝跨窗口误框与窗口半截错切，移动过程防抖不闪烁。
- **捕获态一键直贴**：在窗口自动捕获预览状态下直接按下贴图快捷键即可一步完成捕获并贴图，无需先确认选区再贴图。

### 5. 多贴图对齐边框 + 截图自动隐藏边框
- 当前选中贴图以清晰绿色边框高亮，其余非选中贴图保留柔和对齐边框，便于多图拼接与对齐参考。
- 按下截图热键的瞬间，所有贴图边框自动临时隐藏，保证贴图被再次截入画面时完全干净无框线。

### 6. 首选项「功能选择」与 Apple 风格拖拽排序
- 首选项新增 **「功能选择」** 菜单页，展示与截图工具栏一致的矢量图标及复选框，可一键隐藏/显示任意标注或动作按钮。
- 支持顶部实时工具栏预览与双列卡片流体拖拽自定义排序（弹簧物理插值 + 柔和浮起阴影），配置自动持久化至 `zut.ini`。

### 继承自 sniplite 的全部核心能力
- **极速轻量**：纯原生 Windows API + Zig / C11 / AVX2，低内存占用、瞬时唤醒，支持多屏、混合 DPI 与 HDR。
- **完整标注与再编辑**：矩形、椭圆、箭头、画笔、序号、马赛克、高亮、聚光灯、文字、取色器，支持二次编辑与图层排序。
- **离线 OCR**：可选离线 PP-OCRv6 文字与表格识别模块。
- **区域录屏**：支持录制成 MP4 / WMV / GIF。

---

## 兼容性

- **操作系统**：Windows 10 2004+ / Windows 11
- **架构**：x86-64（amd64）
- **显示支持**：多显示器、混合 DPI 缩放、HDR
- **依赖**：核心程序零第三方运行时依赖（可选离线 OCR 模块使用 ONNX Runtime + PP-OCRv6）

---

## 常用快捷键

| 快捷键 | 功能 |
| --- | --- |
| `F1` | 截图（智能捕获窗口/元素，捕获态可直接按贴图键直贴） |
| `Shift+F2` | 窗口自动滚动长截图 |
| `F3` | 将剪贴板图片或文字贴图置顶 |
| `Shift+F3` | 隐藏 / 显示全部贴图 |
| `F4` | 截图并 OCR 识别 |
| `Enter` | 复制选区 |
| `Ctrl+S` | 保存选区 |
| `Ctrl+T` / 鼠标中键 | 直接贴图 |
| `Ctrl+L` | 选区后启动长截图 |
| `Ctrl+Shift+R` | 区域录屏（MP4 / WMV / GIF） |
| `Esc` | 取消当前操作 |

右键点击托盘图标 → **首选项** 可自定义快捷键、截图工具栏「功能选择」与排序、翻译 API 配置、OCR 与录屏参数。

---

## 命令行

安装版与便携版均支持命令行调用（通过 `zut.com` 包装器在终端中同步输出结果）：

| 命令 | 说明 |
| --- | --- |
| `zut capture` | 交互式截图（同 `F1`） |
| `zut capture --full --out a.png` | 无界面全屏截图并保存 |
| `zut capture --rect 0,0,800,600` | 无界面指定区域截图至剪贴板 |
| `zut pin [image]` | 贴图（省略路径则读取剪贴板） |
| `zut pick` | 打开取色器 |
| `zut ocr [--copy]` | 选区 OCR（`--copy` 直接复制结果） |
| `zut settings [page]` | 打开首选项指定页 |
| `zut status` / `quit` / `version` | 查看后台状态 / 退出 / 版本信息 |

---

## 从源码构建

环境要求：
- **Zig**（推荐 0.17+，自带 C/C++ 工具链与 Windows SDK 头文件）

构建步骤：

```powershell
git clone https://github.com/PillarZzz/zut.git
cd zut
zig build -Doptimize=ReleaseFast
```

编译产物位于 `zig-out/bin/zut.exe`。如需终端命令行支持，可将同目录构建的 `zut.com` 与 `zut.exe` 放在同一安装目录下；离线 OCR 模块放在程序目录的 `ocr/` 文件夹内即可自动加载。

---

## 致谢与许可协议

- 本项目基于 [MrTangLuyao/sniplite](https://github.com/MrTangLuyao/sniplite)（MIT License）二次开发，特此致谢原作者。
- 部分交互体验致敬 **Snipaste** 与 **PixPin**。
- 本仓库继续以 [MIT](LICENSE) 协议开源。
- 可选离线 OCR 模块包含：
  - [ONNX Runtime](https://github.com/microsoft/onnxruntime)（MIT）与 [VC++ Runtime](https://learn.microsoft.com/cpp/windows/redistributing-visual-cpp-files)
  - [PaddleOCR](https://github.com/PaddlePaddle/PaddleOCR) PP-OCRv6 模型（Apache 2.0），ONNX 转换来自 [RapidOCR](https://github.com/RapidAI/RapidOCR)
