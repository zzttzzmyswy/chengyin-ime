# 官方基础词库

preview38 内置 r2，空白学习档案输入 `weixin` 或 `wei'xin` 即可首选“微信”。同音的“威信、违心、维新、唯心”仍可选择。r2 共 184,190 个词条，八条维护者补词的读音和权重公开保存在[现代常用词表](../data/modern.tsv)。

## Windows

从 preview37 升级时先安装 preview38 的 x64 单文件 EXE，重新打开已加载旧输入法的应用。此后基础词库可独立升级。打开“澄音输入法设置 → 关于 → 官方基础词库”可查看版本、检查或回退。取消勾选“登录 Windows 时自动更新官方词库”并应用，可关闭登录时的检查；仍可手动检查。

更新程序通过 GitHub API 核验 main 提交的签名状态，从该不可变提交读取[清单](../data/dictionary-release.json)，再按独立发行标签下载。客户端检查格式版本、文件大小、SHA-256 及实际解码结果，先保存新文件，最后原子切换版本索引。下载失败时保留当前库。手动回退后，登录检查会等待更高版本。受限 TSF 会话使用嵌入词库；个人词库和学习档案始终位于本机。

## Fcitx 5

使用发行包的默认词库时，可从对应的 GitHub Releases 数据版本安装 `chengyin-dictionary_<修订>-1_all.deb` 或 `chengyin-dictionary-<修订>-1-any.pkg.tar.zst`，Arch 也提供同版 PKGBUILD。安装后使用 `fcitx5-remote -r` 重载，或下次启动 Fcitx 生效。程序比较独立包和内置版的修订号，校验 TSV，并保留正在使用的快照。可用包管理器降级或移除独立数据包回到随插件提供的版本。显式指定的自定义 TSV 路径继续优先。

## 维护流程

1. 每周一 04:23 UTC（北京时间 12:23），仓库检查四个获准词源。仅当固定文件有变更才生成草案 PR。现代词和需要复核的读音分别维护在 [modern.tsv](../data/modern.tsv) 与 [review-hold.tsv](../data/review-hold.tsv)。
2. 用 `python scripts/import_daily.py` 离线生成 TSV，再用 `cargo run --release --locked -p chengyin-cli -- --compile data/daily.tsv data/daily.mswydict` 编译二进制。用 `python scripts/dictionary_release.py --refresh` 更新修订、哈希及随包许可，省略参数可验证现有清单。
3. 审查增删、变频、所有首页差异及两种输入模式的历史质量报告。r2 共新增 18 条、移除 1 条错误读音、既有词权重调整 0 条。5,160 组首页记录中变化 13 组，具体候选见[逐页记录](../data/eval/dictionary-r2-pages.tsv)。
4. 已合并的 main 提交通过跨平台检查后，发布工作流核实提交签名，重新构建、比对产物并发布 `dictionary-r<修订>`。二进制、TSV、许可、清单及 Linux 数据包在同一发行页。
