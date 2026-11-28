# 澄音输入法 · Chengyin IME

澄音是一款正在开发的开源中文输入法，长期目标是高性能、低延迟和跨平台兼容。
共享 Rust 核心面向 Windows、Linux X11、Linux Wayland 与 Android；全拼优先，随后双拼。
当前优先交付 Windows x64，并提供 Linux Fcitx 5 预览包。版本见 [version.json](version.json)，下载见 [GitHub Releases](https://github.com/zzttzzmyswy/chengyin-ime/releases)。
完整声母缩写优先匹配同字数词语，如 `ssdd` →“世世代代”；无完整词时再回退。
整词/整句匹配之外可从开头选词组或单字：Windows 默认增量模式会立即提交所选前缀，Fcitx 5 的分段模式会把前缀暂存在预编辑区，等整段选完再提交。剩余拼音在两种模式下都会继续匹配。

## 当前功能

- 预载约 18.4 万条日用字词，包含“微信”等现代常用词；全拼、首拼、声母混输、连续组词组句和离线上屏联想。
- 整句与前缀选词、候选翻页、中间编辑、手工音节分隔（例如 `xi'an`）。
- Windows 本地选词学习：最多 8192 项，动态查询缓存、近期命中率遗忘；支持备份、导入和清除。
- 导入常见搜狗 SCEL、UTF-8 / UTF-16 / GBK 文本、TSV 和二进制词库。
- 八页原生 Windows 设置；系统/白/黑、青瓷、夜航、Q 版鲸鱼娘皮肤，支持自定义 PNG、配色、圆角和留白；自动更新与发行说明。
- 可配置 11 组模糊音及相邻交换、漏字母、QWERTY 相邻键、重复按键；按拼音字母加粗修正位置。
- 自定义词库列表管理；Shift 符号和大写透传；空格提交拼音原文，数字/鼠标选中文。
- 配置自动同步到已激活的应用；中文标点跟随模式；TSF 中/英状态按钮与澄音标识。
- 设置内嵌 Edit、RichEdit 和密码测试框；一个离线安装 EXE，支持修复、升级与失败回滚。

## 平台状态

| 平台 | 目前实现 | 验证边界 |
| --- | --- | --- |
| Windows 10 2004+/11 x64 | TSF、候选、设置、学习、单 EXE 安装器 | 有原生 CI 和隔离安装测试；新版本的真实宿主和物理多屏矩阵仍需验收 |
| Linux X11 / Wayland | Fcitx 5 插件、自定义词库后台切换、Debian/Arch 预览包 | 有无头测试和隔离包生命周期；真实桌面应用矩阵仍需验收 |
| Android | 共享核心 ARM64 编译检查 | 输入服务与软键盘尚未实现 |
| 双拼、Windows ARM64/x86 | 已规划 | 尚未实现 |

这些自动化结果不等同于实机兼容性验收。核心保持初始化后的按键路径零分配，
真实词库下的部分延迟仍未达到项目预算；测量范围与结果见 [性能记录](docs/PERFORMANCE.md)。

## 安装和体验

从 preview38 起，官方基础词库可独立于引擎更新。preview39 内置 r5，完整输入可首选“借书证”“单独清洗”“慢速练习”等词句。输入完整的 `genggaishouhuodizhi` 后，也可从首页先选“更改”。Windows 在设置的“关于”页检查更新或回退。Linux 可安装独立数据包，也可用 `chengyin-dictionary enable` 开启当前用户的每日订阅。输入、个人词和学习档案留在本机。[官方词库维护与更新](docs/DICTIONARY_UPDATES.md)

Windows 原生构建文件名以 `-msvc.exe` 结尾，具体版本见发布页；开发者的 MinGW
交叉构建以 `-gnu.exe` 结尾。安装包自包含，不需要用户安装 Rust、Python 或额外运行库。
安装后注销并重新登录，Win+Space 选择澄音；开始菜单打开设置。
使用、升级、卸载和集中实测步骤见 [Windows 指南](platforms/windows/README.md)。
构建产物不提交到源码库；[GitHub Actions](https://github.com/zzttzzmyswy/chengyin-ime/actions/workflows/ci.yml)
通过 Windows 构建及安装回归后保存安装 EXE，可在对应运行的 Artifacts 中下载。
preview22 将原鲸鱼娘主题更换为首页全身形象的“Q 版大肥鱼”，操作与文件格式见 [皮肤指南](docs/SKINS.md)。
安装后须重开加载旧 DLL 的应用；新版资源管理器地址栏/搜索框的实装验收仍待完成。
Windows preview8–16 阶段已结项；preview17 修复声母缩写优先级，preview18 修复代码审查发现的边界与数据隔离问题，77 项 Rust 与七项原生 Windows 测试通过。
交付、源码整理及后续验收范围见 [结项记录](docs/WINDOWS_PHASE_WRAPUP.md)和[最新状态](docs/STATUS.md)。
最终安装包位于 `build/packages/`，旧交付与测试记录保存在本地 `build/archive/`。
preview17 的[已通过构建](https://github.com/zzttzzmyswy/chengyin-ime/actions/runs/37309334271)
包含六项作业及隔离安装生命周期；preview18 源码 ad84c9d 的
[CI](https://github.com/zzttzzmyswy/chengyin-ime/actions/runs/37314439254) 六作业及安装/升级/回滚/卸载也已通过。
详细[代码审查](docs/CODE_REVIEW_2026-10-05.md)与[修复计划](docs/REVIEW_REPAIR_PLAN.md)记录了已修复和待修复项。
新版本安装后应用矩阵、物理混合 DPI 多屏仍待验收。

Linux 安装与构建见 [Fcitx 5 指南](platforms/fcitx5/README.md)。

## 从源码开始

共享核心要求 Rust 1.82+，Rust 工作区没有第三方 crate 依赖：

```sh
cargo test --workspace --locked
cargo run --release -p chengyin-cli -- --dict data/daily.mswydict --query woxihuanzhongwen
cargo run --release -p chengyin-cli -- --dict data/daily.mswydict --query wxhzw
cargo run --release -p chengyin-cli -- --dict data/daily.mswydict --query "xi'an"
# Linux：格式、静态检查、测试、release 与 C ABI 检查
bash scripts/check.sh
```

CLI 不接管系统键盘；未指定词库时使用 98 条演示词。
Windows 原生构建要求 Visual Studio 2022 C++/Windows SDK、CMake 3.20+、Python 3.11+、NSIS 3.11+：

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\platforms\windows\Build.ps1
```

## 开发文档

- [开发指南](docs/DEVELOPMENT.md)：目录、构建、回归、配置通知、输入与资源生命周期。
- [环境与复现](docs/ENVIRONMENT.md)：本次云环境、工具版本、验证边界。
- [当前状态](docs/STATUS.md)、[本轮任务清单](docs/WINDOWS_TASKLIST.md)、[长期路线](docs/ROADMAP.md)、[preview37 之后的路线提案](docs/ROADMAP_POST_PREVIEW37.md)。
- [架构](docs/ARCHITECTURE.md)、[C ABI](include/chengyin_ime.h)、[搜狗格式兼容](docs/SOGOU_COMPATIBILITY.md)。
- [词库来源](data/README.md)、[第三方许可](platforms/windows/THIRD_PARTY.md)、[集中实测门槛](docs/WINDOWS_RELEASE_GATE.md)。

代码采用 [GPL-3.0-or-later](LICENSE)。词库分别使用 Apache-2.0 与 MIT，转换来源、固定修订和原始许可
保存在 `data/sources`；词库与美术素材的许可独立于代码，清单见[许可说明](docs/LICENSING.md)。Windows 系统字体只通过系统 API 使用，不随项目分发。
