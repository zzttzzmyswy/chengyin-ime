# 官方基础词库

preview39 内置 [r5](https://github.com/zzttzzmyswy/chengyin-ime/releases/tag/dictionary-r5)，共 184,235 条。preview38 也可独立订阅 r5，直接取得“借书证”“节拍器”等词以及“还书日期”等组合。程序更新到 preview39 后，还能利用前后文优先给出“单独清洗”“考试座位”等同音组合。[逐项对照](DICTIONARY_COVERAGE.md#preview39-与-r5-的长输入)

上一批 preview38 安装包内置 r2，曾独立订阅 [r4](https://github.com/zzttzzmyswy/chengyin-ime/releases/tag/dictionary-r4)。r4 有 184,223 个词条。空白学习档案输入 `genggaishouhuodizhi` 首选“更改收货地址”，可先选“更改”再选余串；`weixin` 和 `touping` 仍首选“微信”和“投屏”。[现代常用词及权重](../data/modern.tsv)

## Windows

从 preview37 升级时先安装 preview38 的 x64 单文件 EXE，重新打开已加载旧输入法的应用。此后基础词库可独立升级。打开“澄音输入法设置 → 关于 → 官方基础词库”可查看版本、检查或回退。取消勾选“登录 Windows 时自动更新官方词库”并应用，可关闭登录时的检查；仍可手动检查。

更新程序通过 GitHub API 核验 main 提交的签名状态，从该不可变提交读取[清单](../data/dictionary-release.json)，再按独立发行标签下载。客户端检查格式版本、文件大小、SHA-256 及实际解码结果，先保存新文件，最后原子切换版本索引。下载失败时保留当前库。手动回退后，登录检查会等待更高版本。受限 TSF 会话使用嵌入词库；个人词库和学习档案始终位于本机。

如果正在使用的下载版已是最新修订，登录检查和手动检查会用发布清单校验本地词库及许可文件。文件缺失或损坏时只重新下载受影响的文件，并保留上一版的回退位置。若校验期间手动回退，回退结果优先。

## Fcitx 5

使用发行包的默认词库时，可从对应的 GitHub Releases 数据版本安装 `chengyin-dictionary_<修订>-1_all.deb` 或 `chengyin-dictionary-<修订>-1-any.pkg.tar.zst`，Arch 也提供同版 PKGBUILD。安装后使用 `fcitx5-remote -r` 重载，或下次启动 Fcitx 生效。程序比较独立包和内置版的修订号，校验 TSV，并保留正在使用的快照。可用包管理器降级或移除独立数据包回到随插件提供的版本。显式指定的自定义 TSV 路径继续优先。

直接下载引擎包的用户可以按需开启无人值守订阅。默认由包管理器管理词库。

```sh
chengyin-dictionary enable    # 启用当前用户的 systemd 每日定时器，并立即检查一次
chengyin-dictionary status    # 查看已安装、已缓存和已见过的修订
chengyin-dictionary check     # 立即检查并验证；只在已启用时联网
chengyin-dictionary rollback  # 第一次回到上一份已验证的订阅词库，再次执行回到包管理版本
chengyin-dictionary disable   # 清除订阅选择并停用定时器
```

没有 systemd 用户会话时可执行 `chengyin-dictionary enable --manual`，再用现有调度器定期运行 `chengyin-dictionary check`。订阅器从 GitHub 获取签名验证有效的 `main` 提交，按提交固定清单，核验兼容格式、修订、文件大小及 SHA-256，用引擎解析器校验 TSV 后切换。网络或校验失败时保留可用版本。下载仅含官方 TSV 和许可，存于 `$XDG_CACHE_HOME/chengyin/official`（默认 `~/.cache/chengyin/official`），订阅状态位于 `$XDG_CONFIG_HOME/chengyin/dictionary-subscription`（默认 `~/.config/chengyin/dictionary-subscription`）。订阅器只访问这些专用路径及系统词库修订。

Fcitx 每 30 秒检查本地修订变化。使用默认路径时选择高修订，同修订优先使用已安装的软件包。用户缓存内容损坏时回退到可用的包管理词库。当前组合沿用原快照直到完成或取消，此后的输入采用新词库。自定义基础路径、附加词库和个人学习设置继续有效。

升级时保留上一份订阅词库。回退会在本机核对它的 SHA-256，并用引擎重新解析；缺失、损坏，或系统已有同版及更新版本时，直接使用包管理词库。连续两次回退可以回到系统包。订阅仍开启，定时检查会等待严格高于已回退版本的新修订。

## 维护流程

1. 每周一 04:23 UTC（北京时间 12:23），仓库检查四个获准词源。仅当固定文件有变更才生成草案 PR。现代词和需要复核的读音分别维护在 [modern.tsv](../data/modern.tsv) 与 [review-hold.tsv](../data/review-hold.tsv)。
2. 用 `python scripts/import_daily.py` 离线生成 TSV，再用 `cargo run --release --locked -p chengyin-cli -- --compile data/daily.tsv data/daily.mswydict` 编译二进制。用 `python scripts/dictionary_release.py --refresh` 更新修订、哈希及随包许可，省略参数可验证现有清单。
3. 审查增删、变频、所有首页差异、准确前段的可选性及两种输入模式的质量报告。r4 新增 12 条，只调整既有词“复诊”的权重。增量逐键基线的 5,160 组配置与输入有 10 组改变，涉及 9 个不同的配置与前缀页。一个人工超长输入的合成首选在两种匹配设置下发生变化，其准确前缀“日本酱油”和“日本”都能在原位置选取。[r4 逐页记录](../data/eval/dictionary-r4-pages.tsv) · [r3 逐页记录](../data/eval/dictionary-r3-pages.tsv)
4. 已合并的 main 提交通过跨平台检查后，发布工作流核实提交签名，重新构建、比对产物并发布 `dictionary-r<修订>`。二进制、TSV、许可、清单及 Linux 数据包在同一发行页。
