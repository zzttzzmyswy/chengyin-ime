# 项目状态

## 拼音匹配算法与人机功效优化（preview46）

在不修改 C ABI（`include/chengyin_ime.h`）、二进制词库 v1/v2 格式与 `MSWYUSR1`/`MSWYUSR2` 学习档案格式、且保持 `#![forbid(unsafe_code)]` 与零外部依赖的前提下，对共享 Rust 核心解码、词典边界索引、语法帧、容错/缩写热路径和常用搭配进行了系统性优化：

- **读音验证与声母/零声母准确性**：
  - 修复 `syllables::canonicalize` 规则二将 `nver` 误写为 `nuer` 的缺陷，并补充 `nver`→“女儿”回归。
  - 新增 60 位 `(左字, 右字, 左音节, 右音节)` 读音级边界索引 `ReadingAdjacency`，阻止多音字（如 `大(dai)` 与 `大(da)`）跨读音借用见证；在单字语法帧中对词库内 3–6 字词已见证的内部字音对（如 `包装袋` 内的 `装+袋`）提供定向平局加分。
  - 按 GB/T 16159 隔音规则，在缺少显式撇号时对零声母跨音节拆分施加罚分，并在双音节或句末语气词前禁止无撇号拆分（如 `biaojian` 不再拆成 `biao'ji|an`，`jianchajiaozhua` 不再造出“检查教主啊”）。
- **常见与非常见词组句式解码**：
  - 扩展 `EntryMeta` 读音核验语法标志与词库自推导构词前后缀频度（`suffix_score`/`prefix_score`），统一快/慢路径 `frame_from_meta`，支持 `A没A`、`V+不X` 可能补语（`找不到`）、`的/地/得` 补语/状语帧、`了/着/过` 体貌及句末变化 `了`、`V着+名词`、指量名、动补、`CORE_VERB`/`GLUE_FUNC` 延续约束（`SuffixCheck::NonTerminal`）及可控单字链；取消 `unsupported` 硬词典序压制与 `unsupported > 1` 截断，允许顺畅组合长多词句。
  - 扩充 `data/associations.tsv`（120 → 207 行，覆盖 `的/地/得`、日常时间餐饮与通用高校/软件工程搭配，与冻结独立样本 `modern_holdout_v4.tsv` 零重叠，`Gate` 门控仅 207 对，远低于 512 上限）。
  - 修正 `Session` 阶段 10→11 的 `sentence_index` 重置缺陷，恢复全规则下简拼整句（如 `wxhzw`→“我喜欢中文”）；新增阶段 20 高频当前音节补全提升（`zhongg`→“中国”且保持 `chish`→“吃素”首选）。
  - 改进无全拼解析时的回退路径，对 ≥3 音节非整词覆盖输入启用词+单字混合回退（`FallbackMode::Mixed`）。
- **核心热路径与逐键延迟**：
  - 将 112 KiB `TolerantScratch` 与 `FastScratch` 提升为 `Decoder::compute` 单次复用，结合 `reachable_ends` 可达终点位图、`max_cost = 2`、排序快捷边提前终止、编译期 `NEIGHBOR_MASK` 位图、轻量 `validate_ambiguity` 及阶段 8 多音节单字容错跳过。
  - 仅核对核心处理路径（不含宿主/界面绘制）：`latency_scenarios`（`CHENGYIN_BENCH_ROUNDS=30 CHENGYIN_SWEEP_PASSES=2`，Xeon 2.30 GHz 2 vCPU）下，`target-daily` P50 17.44→1.37 ms（12.7×）、P99 105.40→5.78 ms（18.2×）；`target-correction` P99 25.55→7.32 ms（3.5×）；`corpus-prefix` P50 4.62→0.73 ms（6.3×）、P99 59.44→20.91 ms（2.8×）。详见 [性能记录](PERFORMANCE.md)。
- **输入质量与人机功效**：
  - 真实场景 105 条人机功效评测（`examples/ergonomics_report.rs`，增量模式）：首选率 **38.1% → 89.5%（2.35×）**、首页率 **41.0% → 93.3%（2.28×）**、完成率 **98.1% → 100.0%**、单句选词次数 **2.18 → 1.12**、非打字额外操作 **2.43 → 0.35（下降 6.94×）**、平均逐键耗时 **1,467.3 µs → 619.7 µs（2.37×）**。
  - 冻结未见独立样本 `modern_holdout_v4.tsv`（48 条，零词库/搭配改动）：整体首选 **43.8% → 52.1%**、首页 **45.8% → 60.4%**；≥3 字长目标（32 条）首选 **28.1% → 40.6%**、首页 **28.1% → 50.0%**，平均逐键耗时 **823.7 µs → 397.9 µs（2.07×）**。
  - 官方 `quality.tsv`（580 条，暂存与增量两模式）：首选 **92.4% → 92.6%**、首页 **98.8% → 99.0%**、可达 **99.7% → 99.8%**、`long_sentence` **96.7% → 100.0%**，错误组合率 **0.0%**；`modern_holdout_v1`–`v3` 零退化。详见 [质量基线](QUALITY_BASELINE.md)。
- **验证与仓库状态**：
  - 已清理远端除 `main` 外的全部 62 个历史分支，仅保留 `main`。
  - Linux 本机已通过：`python3 scripts/version.py --check`、`cargo fmt --all -- --check`、`cargo clippy --workspace --all-targets -- -D warnings`、Rust Release 全工作区测试 **232 通过 / 6 显式忽略 / 0 失败**（含零键堆分配与 64 KiB 会话预算 `allocations`、快慢路径逐候选等价、5,160 行重新生成的 `first_page_baseline` 及新增 `tests/matching_ergonomics.rs`）、C11 `ffi_smoke`、C++17 `learning_selection`/`sync_merge_abi`、`test_dictionary_coverage.py`（7/7，冻结样本 SHA-256 校验通过）与 `test_dictionary_sources.py`（5/5）。
  - **未在本机验证**：当前环境为无 `libcurl` 开发包的 Linux 虚拟机，未运行 WebDAV C++ 传输测试、Windows x64 MSVC/TSF 原生构建与 CTest、Fcitx 5 桌面宿主与 Windows 11/Wayland/Android 实机验收（由 GitHub Actions CI 与后续桌面验收覆盖）。

## Android 日常键盘（preview45）

开发包支持候选翻页、页内选词、中英文与符号切换、数字键盘和编辑器动作。
切换模式或编辑框会丢弃未确认拼音，已写入的正文保留。API 26 隔离验收覆盖独立编辑器进程。
持久学习、WebDAV 和 Pixel 5 / API 36 真机验收仍待后续阶段。

## Android 首个开发 APK（preview44）

Android 端通过 Kotlin InputMethodService 和 JNI 调用共享 Rust 解码器。开发包内置完整 r5 词库，支持全拼、点选候选、删除与取消，编辑框分别持有独立会话。构建和 API 26 模拟器验收入口见 [Android 说明](../platforms/android/README.md)。Pixel 5 / API 36、持久学习和 WebDAV 互通留待后续验收。

## 桌面同步目录切换（preview43 候选，MYS-3197）

持锁宿主将活动同步档案的标识保存到 `<profile>.sync.scope`。切换服务、目录或账户时，
队列、同步元数据和上一轮结果随原档案停放；宿主退出后，下一进程可继续未完成的停放或恢复。
设置页按所选档案查看待办，Fcitx 的 `chengyin-sync state` 以只读方式查询。
升级时，缺少归属标记的活动文件保存在 `sync.scopes/legacy/`，其待清除需在确认原档案后重新发起。
此前已经按档案停放的文件在切回时照常恢复。

## 桌面同步凭据读取（preview43 候选，MYS-3196）

Windows TSF 与 Fcitx 5 加载同步设置时只读取本机配置与档案信息。启用后，每轮由后台按服务、目录与账户读取凭据。
切换档案或停用同步时，宿主取消旧轮次对密钥环的等待；迟到的结果会被丢弃。显式凭据管理仍可在关闭同步时使用。
用延时 350 ms 的合成提供器重放未配置、已配置关闭和已配置开启三组启动，宿主线程的读取次数均为 0。
阻塞提供器用例在释放旧查询前确认本地学习落盘及配置切换；真实密钥环与安装版 TSF 的覆盖见原生接棒门禁。

公开的 `chengyin-sync password/status/forget` 与宿主共用服务、目录和账户组成的凭据键。
`--account` 只替换当前服务和目录下的账户，密码仍从标准输入读取。Windows 设置按钮将请求交给持锁进程；
切换档案时通知该进程重新加载，关闭同步时显示提示。关闭设置窗口或停用输入法会取消对结果的等待，
系统凭据调用完成后自行释放提供器。隔离接棒用公开 CLI 配置 Fcitx 凭据，Windows 另从正式设置窗口检验跨进程请求。

## 桌面同步：原生宿主跨系统往返（preview43 候选，MYS-3179）

PR #71 在一次性 Windows runner 的 NSIS 安装生命周期内验证学习。Edit 控件通过 `SendInput` 确认“微信”，
同一实例的写入器落盘后通知后台上传。Windows 同步事务与既有 TSF 保存、导入及清除共用学习档案锁。
锁回归在修复前失败 1/81，修复后在 MinGW/Wine 的宿主测试通过 81/81。

在 Linux 隔离总线与 Secret Service 上，Fcitx 通过按键两次选中“微信”，直接读取 Profile 与回环 HTTPS 导出均为 2。
关闭服务后再选“吴”，该词磁盘计数从 1 到 2，同地址重连后欠传完成。[原生往返校验](https://github.com/zzttzzmyswy/chengyin-ime/actions/runs/46599940563/job/142483436307)
已通过：Windows 学 1 次，Fcitx 学 2 次，交换后双方磁盘档案与各自远端导出均为 3。
Arch 配方固定到同一产品提交 `527d0131`。真实桌面与真实账户的兼容性留待实机验收。

## 桌面同步：第三轮复验的两个缺陷（preview43 候选，MYS-3178）

- **从旧候选升级的档案**：`fdf0ac14` 在从未配置同步的安装上清除时记录了临时身份却不写 `sync.device`。
  新版另行铸造身份，便把上一轮自己的队列判为「另一台设备」，首次清除返回 `config`、新词留在盘上，随后首次
  启用也不上传。现在没有身份文件时**采纳事务中已记录的身份**并持久化；有身份文件时仍以文件为准，真正异设备
  的档案照旧拒绝。
- **轮次记录按同步档案归属**：`.sync.round` 原来只按安装身份读取且不随作用域停放，于是目录 B 或新账户会读到
  目录 A 的 `ok/已收敛/上传完成`。现在它与元数据、待办一起由 `adoptScope` 停放/恢复，记录内写入 `Scope=`，
  读取时同时核对档案与身份；未运行过的档案报告「未运行」，切回 A 时 A 的轮次随档案回来。`syncState` 的队列
  摘要也先经 `adoptScope`，否则切换目录后仍读旧档案的待办。
- 顺带修正测试夹具 `tests/webdav_test_server.py`：URL 根无路径前缀时 MKCOL 会二次创建集合，`FileExistsError`
  未被捕获而中断请求；按 RFC 4918 回答 405。

## 桌面同步：第二轮复验的两个缺陷（preview43 候选，MYS-3178）

- **重复本机清除与首次启用**：未配置同步的安装原来每次清除都临时铸造一个新设备身份，第二次清除便被
  `openLocal` 当成「另一个已存在的身份」整份拒绝（返回 `config`，本机学习原样保留），随后首次配置也因身份
  不一致而报 `config`。现在清除提交时使用本安装的**持久身份**（首次清除经 `loadDeviceFile` 创建
  `sync.device`），重启、重复清除、随后首次配置账户都用同一份；真正属于另一台安装的档案仍被拒绝。
  用例逐步实读磁盘：旧词 1 → 清除后 0 → 新词 1 → 再清除后 0 → 再次学习后 1（`tests/sync_loopback.sh`
  的三个独立进程与 `tests/sync_host_unit.cpp` 的五组新用例）。
- **同步开启时的清除范围**：`Host::clearLearning` 原来把清除服务的开关置为关闭，使 `clearLocalLearning()`
  退化为仅本机清除——本机词频归零而该同步档案已同步的记录仍在，与 MYSWY 确认的单一操作决定不符。现按当前
  `Enabled` 构造，开启时同一次操作也排入远端清除义务（`clearPending`，断网先清本机、重连补传）。
- **跨进程轮次状态**：worker 每完成一轮就把计数与固定词形式的错误类写入档案旁的 `<profile>.sync.round`，
  `Host::syncState()` 再与 `<profile>.sync.pending` 合并，因此设置进程、`chengyin-sync state` 与持有
  worker 的宿主报告同一结论，可区分未运行 / 成功 / 断网待传 / 有待补传 / 尚未配置，不再出现「由另一个进程
  持有任务」这种无信息答复。Fcitx `state` 与 Windows 设置页都改为读它。

## 桌面同步：Windows 与 Fcitx 5 设置入口（preview43 候选）

首轮验收退回后修正：清除学习记录（或收到合并结果）之后的第一次上屏不再被「档案已被外部更改」
拒绝——同步 worker 经 `FileStore` 发布的档案由 `ProfileStore` 采纳（`adoptExternal`，以及 worker 应用
新一批选择前的 `refreshFromDisk`）。凭据改为按同步档案（服务根 + 目录 + 账户）存放，两个服务共用登录名
时互不串用。新增 `chengyin-sync now/state` 与 Windows 设置进程 → 已激活宿主的配置重载，跨系统收敛由
`tests/sync_cross_system.sh` 在隔离服务上验证，两端各自从磁盘读出 1+2=3。

两端接入同一个宿主层（`platforms/common/sync_host.*`、`sync_settings.*`）：设置与 16 字节安装身份、
同一用户会话内只跑一个 worker（Windows 命名互斥量、Linux `flock`）、账户/服务器/目录各自的作用域，
以及 MYSWY 确认为单一操作的「清除学习记录」。凭据分别存在 Windows Credential Manager 与 Secret Service，
密码不进配置文件、日志、命令行或截图。[宿主导入契约](PROFILE_SYNC_TRANSPORT.md)

- **Windows**：设置新增「同步」页，提供开关、HTTPS 服务根、目录、账户、保存/删除凭据、立即同步、状态与清除；
  密码框为只写，留空表示保持已保存凭据。同步只在设置页与凭据库读写时不阻塞按键：学习保存后仅通知后台。
  合并结果通过既有 `LearningEpoch` 通道发布，其他应用按原规则重载。
- **Fcitx 5**：`conf/chengyin.conf` 新增 `[Sync]` 分组（`Enabled`/`Server`/`Directory`/`Account`），
  密码用 `chengyin-sync` 存进 Secret Service；引擎构造宿主、学习后请求一轮，事件循环定时把完成的一轮
  通过 `ProfileStore::reload` 发布给空闲会话。
- **验证**：共享宿主层 140 项断言；Windows 原生 68 项（含 Credential Manager 真实写入/更新/删除/双账户隔离）；
  Fcitx 集成 27 项，在私有 D-Bus 会话加真实 gnome-keyring 时 46 项（含 Secret Service 往返与账户隔离）；
  Fcitx CTest 14/14；Windows 原生 CTest 13/13；PR 检查 8/8 加 arch-package 通过。学习路径首页与基线逐字节
  一致（本卡未改排序或学习格式）。同步关闭、或学习开关关闭时，宿主不写任何文件、不取锁、不起 worker。

待真机确认：Windows 11 实机设置页外观与凭据管理器条目、Fcitx 真实桌面（X11/Wayland）下关闭再启用同步的续传表现。

## 桌面 WebDAV 传输（宿主接入前）

preview41 发布的 Rust 核心和 C ABI 可交换设备快照，合并离线确认并传播清除。已覆盖首次空同步、三端转发、重启、重放和容量拒绝。[格式与持久化契约](PROFILE_SYNC.md)

`platforms/common/webdav_sync.*` 新增桌面共享的后台传输：HTTPS Basic/Digest（含应用专用密码）、
每设备一个远端文件、按核心契约在重连时补齐清除、有界退避、待办队列与可恢复的单文件事务。
Windows 用 WinHTTP、Linux 用 libcurl，认证由共享层统一计算。
隔离 HTTPS WebDAV 服务上的两台设备端到端用例覆盖空首次交换后离线 1+2 收敛为 3、重复重放、
断网清除与重启续传、回执丢失、上传中新增确认、401/403、超时/5xx 与超大快照。[传输接口与边界](PROFILE_SYNC_TRANSPORT.md)

preview42 候选在关闭同步后清除本机时切换学习来源，保留先前同步清除的覆盖范围和待办。重启后可继续完成离线清除；已完成的清除不会重复覆盖对端的新确认。

系统凭据库与两端设置入口属于下一张卡：Windows 的 Credential Manager、Fcitx 5 的 Secret Service 尚未接入，
传输模块目前由测试直接驱动。

## preview39 · 全拼长输入与官方词库 r5

- v3 原先不在任何候选页的 14 个长输入，如今全部首选。24 个长目标中 23 项首选，24 项均在首页。补入“借书证”和“节拍器”两个完整名物，另外 12 个目标由词块组合。只给 preview38 更新 r5，其中 6 项可直接成为首选；其余 8 项随 preview39 的搭配生效。[逐项原因与排序](DICTIONARY_COVERAGE.md#preview39-与-r5-的长输入)
- r5 增加 12 项，保留全部既有词条及权重，二进制 SHA-256 为 `f5915b57f1a0f106e855feef4e8e5d71032f080aa38253d8d4b3553a9d273aac`。两代引擎分别用自己的词库回放，四种配置的 146,377 项准确前段全部保留。完整拼音可先选“单独”“慢速”“补全”“戴好”再处理剩余输入。[选词回归](../crates/ime-core/tests/daily.rs) · [更新与回退](DICTIONARY_UPDATES.md)
- 独立 v4 在修改前冻结。两个版本均为 21/48 首选、22/48 首页，逐项名次及首选文字一致。较长输入仅 9/32 首选，还有 23 项未召回。下一批优先寻找这些跨场景缺口的共同原因，另冻 v5 验收。历史 580 条和 v1、v2 的所有目标名次与首选均保持。[独立评测及长度分层](DICTIONARY_COVERAGE.md#独立样本-v4-与原有前段)
- 本机 Rust Release 全工作区通过 184 项，含稳态逐键零堆分配和 64 KiB 会话预算；Windows x64 MSVC 的 11 项 CTest 全部通过。隔离 Ubuntu 的 Fcitx CTest 通过 11 项，X11 和 Weston Wayland 下的 GTK3、Qt5 编辑框均验证“单独清洗”和分段“还书日期”上屏。修复了有选词记录时暂存余串 `riqi` 会误收“日子”的游标问题。增量逐键的核心 P99 中位数在纠错场景变化不足 0.1%，在日常及长输入场景增加 7.8%。两项均通过三轮配对回退门槛。[测量条件与分位数](PERFORMANCE.md)

## 官方词库 r4 · 长词组合与中途选词

- preview38 的现有订阅可接收 r4。新版新增 12 个词条，保留全部旧词，只有“复诊”调整了既有权重。184,223 条词库的二进制 SHA-256 为 `4010d208c9aefcfa177b0e475b8d8d30d64e1d3c449ee10e1c2577abfdf3cfa1`。[词库发行](https://github.com/zzttzzmyswy/chengyin-ime/releases/tag/dictionary-r4) · [更新方式](DICTIONARY_UPDATES.md)
- v2 的 6 个缺口全部进入首页，5 个首选，“食材”排第 3。原先 6 个首页非首选中，“复诊”由第 2 升至第 1，其余 5 个常见同音词保持原序。v1 的 25 项、历史评测的 580 项在两种模式下逐项保持首选和目标名次。[逐项排序依据](DICTIONARY_COVERAGE.md)
- “更改＋收货地址”“去冰＋少糖”“取药＋窗口”的组合可用于替换前段或调换顺序。在完整拼音中也能先选“更改”或“周末”；自动测试分别核对已消费的键数、剩余拼音、宿主确认后的学习和最后一次上屏。另有四个长输入前缀专门核对“宜宾”仍能从首页选取。[分段回归](../crates/ime-core/tests/daily.rs)
- 新冻结的 v3 共 48 条，两版都是 24 条首选、30 条进首页、1 条翻页命中、17 条未召回。两种模式的逐项名次和首选完全相同。下一批优先从 14 个较长的遗漏中区分基础词缺失和跨词同音竞争，继续用独立样本和中途选词门禁验收。[新样本及分层结果](DICTIONARY_COVERAGE.md#新样本验收与中途选词)
- Windows 的 Rust Release 与隔离 Ubuntu 的 Debug 各有 181 项通过。Linux 的 C11 ABI 与 C++17 学习接口检查通过，Windows 原生 MSVC CTest 有 11 项通过。隔离 Ubuntu 上的公开 preview38 DEB 从经清单核验的临时 r4 缓存取词，在 X11 和 Weston 的 GTK3、Qt5 编辑框中分别完成分段输入。主分支发布流程还会在公网验证原版 Windows 与 Linux 客户端的订阅升级。[宿主验收脚本](../platforms/fcitx5/test_toolkit_hosts.sh) · [核心逐键耗时](PERFORMANCE.md)

## 官方词库 r3 · 全拼现代词召回

- preview38 通过原有词库订阅接收 r3。新版有 184,211 条，新增 21 个词，保留全部旧词，唯一既有权重调整是“绵密”从 1 到 2。空白档案输入 `mianmi` 时，“绵密”仍居首、“免密”第二；其余九个原先找不到的词均成为首选。数据 SHA-256 为 `b09b3985d9bcd072bb2a3d34a1baea36dd41580b62324717ac5db516e615617c`。[数据发行](https://github.com/zzttzzmyswy/chengyin-ime/releases/tag/dictionary-r3) · [更新方式](DICTIONARY_UPDATES.md)
- 暂存与增量各自回放，v1 的 25 项由 14 项首选、15 项前九升至 23 项首选、25 项前九。提前冻结的 v2 共 30 项，两库的 18 项首选、24 项前九以及逐条名次均相同。580 条历史评测的逐项名次和首选也保持一致。5,160 组输入的逐键对照只有 8 组变化；逐一检查其 20 个不同前缀页，首选全部保留。[评测与方法](DICTIONARY_COVERAGE.md) · [逐页差异](../data/eval/dictionary-r3-pages.tsv) · [性能对照](PERFORMANCE.md)
- 下一批优先分析 v2 中未召回的 6 项和排在第 2 至 9 位的 6 项；涉及整句组合时，同时保护中途选取准确前缀的能力。若使用 v2 作调校依据，另冻新样本验证泛化。

## preview38 · 官方词库 r2 与桌面学习修复

Windows x64 单文件 EXE、Ubuntu 和 Arch 软件包已从通过检查的主分支提交 `b03a1f1d` 发布。Windows EXE 的 SHA-256 为 `fde6feaa2b8bd6a5e055b7e4917798c00a98dab03503a0319eddba424f9aa5b9`。Windows WinHTTP 更新器和 Linux 订阅器均已用隔离的旧修订，通过公开网络取得并验证独立发布的 r2。Windows 新会话输入 `weixin` 后首选并上屏“微信”。合并后的首次每周词源任务也已实跑，四个词源均无内容变化，生成了覆盖率报告。[程序下载](https://github.com/zzttzzmyswy/chengyin-ime/releases/tag/v0.1.0-preview38) · [官方词库 r2](https://github.com/zzttzzmyswy/chengyin-ime/releases/tag/dictionary-r2) · [主分支检查](https://github.com/zzttzzmyswy/chengyin-ime/actions/runs/46107559108) · [词源巡检](https://github.com/zzttzzmyswy/chengyin-ime/actions/runs/46107569399)

- 已安装的 Fcitx 包在首个输入上下文开放前加载官方基础快照，修复首次 `weixin` 误走演示库并得到“我eixin”预编辑的问题。隔离 Ubuntu 24.04.4 已验证 GTK3、Qt5 的 X11 编辑框和 Weston 13 下的原生 Wayland 编辑框。输入由真实按键送达，两端均断言预编辑和最终正文。Wayland 本次覆盖工具包输入法模块，桌面合成器原生输入协议、候选定位和物理缩放仍待实测。
- Linux 提供显式启用的用户级订阅。直接下载发行包的用户可运行 `chengyin-dictionary enable` 开通每日更新。独立系统包同版优先，订阅版可先退到前一个已验证版本，再退到系统包；用户的词库和学习档案各自保留。含订阅的 Alpine 原生套件通过 11/11 项。

- 空档案输入 `weixin`、`wei'xin`，日用词库在默认/全匹配与暂存/增量四种组合下均首选“微信”。r2 共 184,190 条，二进制 SHA-256 为 `4fdd214f8ca2a799deef403798b006efefc80191f811067534f5887cce89c7aa`。580 行历史语料两种模式的 Top-1/Top-9/可达率保持 92.4%/98.8%/99.7%。[构建、更新与回退](DICTIONARY_UPDATES.md)
- 修复未确认前缀影响后续排序、Windows 清空时的跨代整词学习及短时锁冲突重试、Fcitx 清空或导入与排队选词竞争。Windows x64 MSVC 原生 CTest 通过 11/11 项。托管 Windows Server 2022 桌面使用已安装的 TSF，通过真实按键在 Edit 和 RichEdit 各上屏一次“微信”。隔离 Ubuntu 24.04.4 和 Alpine 3.23.3 的 Fcitx 原生套件均通过 11/11 项。
- 仓库工作流负责每周词源检查、跨平台离线重建和发布。安装器在隔离系统验证，真实应用和物理混合 DPI 另行记录。[本批变更与后续事项](PREVIEW37_REVIEW_ROADMAP.md)
- 每周报告检查长词族和独立现代词样本。以旧库回放，“微信”在遗漏提名中排第 4，有 23 个长词作为依据。冻结的 25 条独立现代词中，r2 在两种输入模式均有 14 项首选、15 项进前九、10 项未检出。后续全拼优化以这些缺口与新冻结样本区分训练和验收。[覆盖审查与复现方法](DICTIONARY_COVERAGE.md)
- 本机全工作区 Rust Release 通过 175 项，5 项显式忽略（含单独运行的生成/对照工具）。同一核心比较 r2 与旧词库，默认调度时日常与长串场景 P99 中位数增加 15.2%，固定逻辑核复测下降 13.4%，两次测量未得到一致方向。真实 APT 与 pacman 均把已安装的 preview37 升级到 preview38。[性能范围与分位数](PERFORMANCE.md) · [合并请求及持续集成记录](https://github.com/zzttzzmyswy/chengyin-ime/pull/61)

## MYS-2270 阶段 2：连选组词一次即入首页第 2 位 · preview37

- **现象与根因**：连续分段选出的词库外组合（`quanjiatong` 选 `全家` + `桶` → `全家桶`）**选过 1 次后**重打同一拼音，首页**没有** `全家桶`；第 3 次选完后才出现并排第 1。`learn_commit` 早已把整串 `quanjiatong => 全家桶` 写入 profile（`PhraseBuffer`），但 `全家桶` 不在词库属「未见证」文本，`Profile::reliable` 要求 `has_repeated_evidence`（`count >= 3` 且近期命中 ≥ 3），于是第 1、2 次的证据被完全丢弃、界面上不可见。
- **机制**：`Profile` 新增 `pub(crate) fn provisional(row, attested)`，表达「已确认、词库未见证、尚未取得重复证据」这一中间态：`!attested && count >= 1 && 近期命中 >= 1 && !has_repeated_evidence`，并且与 `reliable` 共用同一条质量地板（`survives_recent_misses`：`trials >= 8` 且命中不足三分之一即淘汰，原判断原样提取为自由函数，`reliable` 语义零变化）。`refresh` 的 profile 扫描在「`reliable` 不通过」时不再直接丢弃，而是挑出 `(count, sequence)` 最大的 1 条记为 `Session::provisional`；页面取完并 `rank_first_results()` 之后由 `insert_provisional()` 插到**第 2 位**（若原本没有候选则第 1 位）。因此可靠条目的既有位置、既有排序一律不动，首页变化形态是「插入一条、其余顺序不变」。
- **偏差一 · `hits >= 1` 的必要性**：v1 遗留行只有累计次数、没有近期命中证据，若把 `count` 当「已确认」就会让老词库里的未见证行整体复活——实测会直接打破 `photo_quality.rs` 的 `legacy_pairs_cannot_promote_through_typo_recall`（v1 行 `paizhao => 拍找` 挤进首页）。同理，命中已被 epoch 衰减归零的行也继续不出，与既有「衰减后须重新积累命中」的规则一致。
- **偏差二 · 只认精确匹配**：暂定条目只考虑 `accurate`（行 key 与当前输入完全相同）的行。任务卡写的是「暂定学习条目」，未限定匹配方式；若把模糊/纠错召回的行走同一条通道，用户为**另一个拼音**做过的一次确认会被搬到眼前这个拼音的首页——实测 `quality.rs` 的 `lizi` 用例里，为 `nizi` 记录过一次的 `拟字` 借 n/l 规则跳到 `lizi` 首页第 2 位。普通模糊召回（走 `exact_history`/`recalled_history` 的既有通道）不受影响。
- **偏差三 · 须逐字可读（合并前由技术负责人补）**：暂定条目还要求 `Dictionary::composes_by_characters(text, key)` 为真——每个字都能在词库里作为单字、按顺序对应 key 的一个音节读出。连续分段选出的组合天然满足；只由**已移除的附加词库**拼出的词（Fcitx `test_dictionary_library` 里 `zhuce => 注册表`）不满足。缺这道闸时，附加词库里的词被用过一次后，词库移除了它仍出现在第 2 位，PR CI 的 Fcitx 5 `fcitx5-dictionary-library` 7 条断言失败（B.3/C.10/F.9/F.10/F.13/G.8/G.11）；加闸后本机 Fcitx CTest 10/10 通过。
- **Windows 测试断言随语义更新**：`platforms/windows/test_ui.cpp` 原断言「只记过 1 次的误选 `zhengzebiaodashi ⇒ 正则表达是` 除 Top-1 外不得作为整串候选出现」与本阶段设计直接冲突（该词组可逐字读出且选过 1 次）。改为：第 1 位 `正则表达式`、第 2 位 `正则表达是` 且覆盖整串、第 3 位起仍为前缀候选。核心同配置实测首页 `正则表达式 / 正则表达是 / 正则表达 / 正则 / 郑泽`。代价：一次误选的组合也会出现在第 2 位，直到按既有命中率规则被淘汰。
- **发版**：[v0.1.0-preview37](https://github.com/zzttzzmyswy/chengyin-ime/releases/tag/v0.1.0-preview37)（target `fe820ff`，PR #57 合并 `002fab7`、PR #58 合并 `f1f1c25`、PR #59 发版 `fe820ff`；Windows EXE/deb 取自 `main@fe820ff` 的 Actions run 39510761406，windows-tsf / fcitx5 / portable-core / rust (ubuntu / windows) 通过）。`version.json` bump 到 `0.1.0-preview37`，`platforms/windows/version_generated.h` 同步生成，`packaging/arch/PKGBUILD` 与 `README.arch` 已 pin，`python3 scripts/version.py --check` 通过。PKGBUILD 归档 SHA256 `55ff3721…`（连续两次下载一致）。AUR `fcitx5-chengyin` 已推送 `4fa629d`（PKGBUILD + .SRCINFO），Arch 包由固定源码 `makepkg -f` 重建、`check()` 内 CTest 10/10、隔离 pacman 生命周期通过（install/reinstall/upgrade/remove，用户配置与私有词库未被触碰）。仍为预发布。
- **适用范围**：暂定条目在 `matching_options` 为 0 与非 0、增量与非增量四种组合下都生效（同一段代码）；单音节（`single_syllable`）不参与——单字车道本就是「一次命中即领衔」，无需暂定位。多条候选时取 `(count, sequence)` 最大者。
- **缓存一致性**：`profile_cache::HistorySelection` 增加 `provisional: Option<u32>`，命中缓存时与未命中走同一份暂定判定，`cargo test --test history_cache` 通过。Profile 二进制格式未改，`to_binary` 前后逐字节相同。
- **质量门禁零回退**：`quality_report` 默认与 `--incremental` 两种模式，`main@002fab7` 与本分支各 72 行汇总输出（580 条语料）逐行逐字段完全相同（Top-1 92.4%、Top-9 98.8%、可达 99.7%），仅首行 `load=` 墙钟时间不同。Top-1 正确率未下降。
- **首页变化形态**（逐行对照，580 条语料 × 两种模式）：非 learn 类别（`fuzzy`/`homophone`/`initials`/`long_sentence`/`prefix`/`single_char`/`typo`/`whole_word`/`alias`/`learn`）**逐字相同**；`learning` 类别共 **20 行**变化，两种模式各 20 行、集合相同。每一行的形态都是「Top-1 不变、第 2 位插入一条此前不在首页的未见证文本、其余顺序不变、第 9 位被挤出首页」，20 行全部符合，0 例例外。这 20 行正是 `quality.tsv` 里构造的「一次选词即应上首页」负例（`ln;reject_one_off`），此前它们的期望文本只能靠词库里的同音词命中，现在未见证的误选文本按设计出现在第 2 位——但**期望文本仍是 Top-1**，因此该类别各项指标不变。
- **测试**：新增 `crates/ime-core/tests/provisional_phrase.rs`（7 例，每例覆盖 incremental × matching 四种组合，使用 `data/daily.mswydict`）：一轮后 `全家桶` 到第 2 位且 `全家童` 仍第 1；未学习时首页无 `全家桶`；第 2 轮仍第 2 位；第 3 轮提升到第 1 位（与改动前一致）；已见证词 `quanjia => 劝架` 选 1 次后的位置与 `main` 实测一致；单音节车道不受影响；无法逐字读出的未见证行（`全家桶桶`）选过 1 次也不出现，对照行 `全家桶` 出现在第 2 位。负控：在 `main@002fab7` 上同一文件为 3 通过 / 3 失败（三条关于暂定条目的用例全部失败）。`crates/ime-core/tests/quality.rs` 的 `word_and_character_pipelines_have_separate_history_and_accuracy_tiers` 两处断言随新语义更新：原先要求「只选过一次的未见证行 `利兹` 必须不出现」，该夹具词库没有 `兹`，`利兹` 无法逐字读出，因此仍不出现（与改动前一致），断言改为 `例子`、`李子` 领衔且 `利兹` 不在页面；保留「为 `nizi` 确认的 `拟字` 不得出现在 `lizi` 首页」这条更强的断言。其余断言与 `data/eval/first_page.txt` 未动。
- **未做**：未在 Fcitx 5 / Windows 实机验证；自动化结果不等于实机兼容性验收。未发版——按设计两阶段合并后统一发 preview37。

## MYS-2270 阶段 1：非增量模式补齐前缀候选车道 · preview37

- **现象与根因**：非增量（legacy）模式是 Fcitx 5 现行路径，多音节输入只给整句/整词，缺少二字/单字前缀候选。实测 `data/daily.mswydict`：`quanjiatong` 在非增量 + 任一模糊音/纠错开启时首页只有 `全家童`；`nihaoma` 在非增量下（选项全关亦然）只有 `你好吗`。根因在 `crates/ime-core/src/session.rs`：`prefix_ends` 的收集（原 `:1338`）、普通车道 phase 3（原 `:751`）、匹配车道 phase 13（原 `:1157`）都被 `self.incremental` 门控；非增量改走 `Decoder::decode` 填的 `segments`，而该函数在 `options != 0` 时提前返回（`decoder.rs`），`nihaoma` 这类有整词的输入又被 `decoder.count > 0 || !lexical_matches` 挡掉。
- **机制**：两种模式共用同一条 `next_prefix()` 前缀车道。`prefix_ends` 在两种模式下都收集；增量模式照旧在普通车道 phase 3 与匹配车道 phase 13 读它，非增量模式改在**两条车道的最后一个 phase（19）**读——即整句、整词、字符、补全全部出完之后。这样非增量页面只会「追加」，不会因为前缀候选提前插入而挤掉它原有的候选（实测若插在 phase 3，无模糊音格的 1,199 个首页会丢词）。`exact_prefix` 保持仅增量计算：它会改写 `decoder.decode` 的整句图（`graph_options`）并触发 phase 13 的提前前缀逻辑，非增量下必须为 `false`，整句/整词候选才与改动前逐字相同。选中前缀后的交互语义不变：非增量仍是「暂存、可回退」（选 `全家` 后 preedit 为 `全家tong`、`commit()` 为空、剩余部分继续出候选）；增量模式行为不变。
- **排序（与设计的偏差之一）**：`rank_first_results` 里「前缀类候选让位给覆盖整串输入的候选」这条规则原先以 `self.incremental` 为前置条件。前缀车道对非增量生效后，若不加这条前置，非增量 + 全规则下 `全家童` 会被 `全家` 挤到第 6 位（`全家童` 是模糊匹配出的整句，`unsupported_join=1`，排序键先比 origin class 再比该标志）。因此把前置条件改为「`incremental || matching_options != 0`」：与旧的 `incremental` 相比只多覆盖「非增量 + 有模糊音」这一格，其余三格是恒等变换。**不能**只按「`consumed() < 整串长度`」判定——无模糊音时非增量的旧 `segments` 补全词同样短于整串，那样会把 293 个原本就有的补全词挪位（实测）。
- **质量门禁零回退**：`quality_report` 默认与 `--incremental` 两种模式，`main@330e234` 与本分支各 72 行汇总输出（580 条语料）逐行逐字段完全相同（Top-1 92.4%、Top-9 98.8%、可达 99.7%），仅首行 `load=` 墙钟时间不同。
- **非增量首页变化形态**：`crates/ime-core/examples/legacy_first_page_diff.rs` 对 `data/eval/quality.tsv` + `data/eval/prefix.tsv` 全部输入、非增量 × matching ∈ {0, 全掩码} 各取首页 9 条，比对 `main@330e234` 与本分支（2,580 输入 × 2 配置 = 5,160 组）：**Top-1 改变 0 组、重排 0 组**。no-rules 1,821 组完全相同 / 707 组仅追加；all-rules 502 组完全相同 / 1,075 组仅追加 / 951 组「由空到有」（该格原首页为空——`Decoder::decode` 在 `options != 0` 时直接返回，整句也未解码成功——新页面的每条都是新增）。
- **测试**：新增 `crates/ime-core/tests/prefix_lane_legacy.rs`（3 例，三个用例均覆盖 incremental×matching 四种组合）：`quanjiatong`/`nihaoma` 的首条与首页归属；选中 `全家` 后的分段语义——非增量暂存（`preedit=全家tong`、`commit()` 为空、再选得 `全家桶`），增量立即提交（`preedit=tong`、`commit=全家`、再选得 `桶`），两者都是既有行为、本阶段未改，用例只是把它钉死。负控：在 `main@330e234` 上跑同一文件为 0 通过 / 3 失败。`crates/ime-core/tests/quality.rs` 两处断言随新语义更新（前缀字符可以出现在整词候选**之后**——断言按固定整词与首个前缀字符的先后关系写死，反转页面会失败；整串候选仍须是已见证词），其余断言未动。增量模式首页基线 `data/eval/first_page.txt`（5,160 行摘要）零变化。
- **未做**：未做 Fcitx 5 实机验证；自动化结果不等于实机兼容性验收。连选组词记忆（同一组合需选满 3 次才上首页）属阶段 2，本阶段未改 `profile.rs`。

## MYS-2223 词库外组合的字符回退 · preview36

- **现象与根因**：词库完全没有写下的组合（典型是生僻人名）此前没有任何候选覆盖整串输入。句图对每个词边界查 `transition`，两侧都是单字又无搭配证据时 `Pair.allowed == false`，路径被跳过；即便放行，`unsupported > 1` 也会剪掉第二个未见证边界。于是「张|泽|涛」三段全无见证时 `lengths[0] == 0`，首页只剩前缀词与首字。实测 `zhangzetao` 改动前首页为 漳州/长子/张嘴…，无任何三字候选。
- **机制**：仅在「没有任何全拼解析到达输入末尾」（`lengths[0] == 0`，且在缩写重试**之前**取值）时，用**仅单字边**重建一次句图并允许无见证相邻。`transition` 照常计 −6.0 未见证罚分。四道闸门：零全拼解析、`parses_completely`、音节数 ≥ 2、非 `protected_word`。模糊/纠错/缩写/预测车道不放宽。
- **为什么不放行多字词边**：对照实验显示放行后首页立刻出现 `乳癌你红海鸥`（`ruanhong`）这类跨无见证边界拼出的词串，并改写上千个既有首页。只允许单字边，回退产出必然是「一字一音节」直读串，无法表达这种垃圾。
- **覆盖率**（`data/daily.mswydict` 184,173 条）：无全覆盖候选的输入 `quality.tsv` 74 → 47，`prefix.tsv` 956 → 493。剩余为模糊音/纠错类输入与半截音节前缀（按设计不生成整句）。
- **质量门禁零回退**：`quality_report` 默认与 `--incremental` 两种模式 580 行逐行逐字段完全相同（Top-1 92.4%、Top-9 98.8%、可达 99.7%）。
- **首页位置变化（复核订正）**：此前记作「4,095 页不变、960 页**仅追加**、1 页等分交换」不准确。以**末页全量候选**逐条比对（2,580 输入 × 2 配置 = 5,056 组，`main@6566763` vs 本分支）实测：4,095 组候选完全相同、**0 组仅追加**、961 组重排，其中 **954 组首页 Top-1 改变**。
  变化形态是回退串**排到了第 1 位**，而非追加在末尾。判据：Top-1 改变的 954 组里，新 Top-1 全部是词频 0 且**拼写完整覆盖输入**的直读串；旧 Top-1 只有 1 组能覆盖整串（`yuangshengzhi` 的等分词对调），其余 953 组本就是**前缀补全词**（`lajiu` 垃圾只覆盖 `laji`+补全、`qingpeng` 请只覆盖 `qing`+补全），并未覆盖用户输入的整串。因此这不是「有词频的词被无词频的词顶掉」，而是「不覆盖的补全词让位给覆盖整串的直读串」。
  仍成立的不变量：没有任何**已见证且拼写覆盖整串输入**的候选被词频 0 的候选压过（0 例）；没有丢失覆盖能力（0 例）。唯一例外是 `yuangshengzhi` 丢失 3 条词频 0 候选（`元公升职`/`元公生殖`/`元高升职`）、`元高升值`/`元高升至` 同频等分对调。
- **副作用面**：全部 961 组改动里，真正属于用户报告症状（页面候选 < 10 条且无覆盖整串的候选）的只有 **102 组中的 9 组**；其余 952 组页面本来候选充足（长的多词输入由补全词领衔，改动后换成直读串）。`quality.tsv` 的 Top-1 正确率变化为 0 正 0 负。
- **测试**：新增 `crates/ime-core/tests/unattested.rs`（9 例，6 例用小型手写词库逐条钉住约束）；新增 `crates/ime-core/tests/unattested_position.rs`（4 例，全部用小型手写词库，钉住「整串已见证词压制回退」与「partial 已见证词让位给全覆盖」两种位置形态，并做过负控：关掉回退时其中 2 例会失败）。`scripts/check.sh` 全套通过，`cargo test --workspace --locked --release` 160 通过 / 0 失败。
- **发版**：[v0.1.0-preview36](https://github.com/zzttzzmyswy/chengyin-ime/releases/tag/v0.1.0-preview36)（target `9ff6424`，PR #53 合并 `a733876` + PR #54 发版 `9ff6424`；Windows EXE/deb 取自 `main@9ff6424` 的 Actions run 39121013443）。`version.json` bump 到 `0.1.0-preview36`，`platforms/windows/version_generated.h` 同步生成，`packaging/arch/PKGBUILD` 与 `README.arch` 已 pin，`python3 scripts/version.py --check` 通过。PR #53 与 #54 各自的 pull_request 与 push run 均 6/6 通过。PKGBUILD 归档 SHA256 `82419270…`（连续两次下载一致）。AUR `fcitx5-chengyin` 已推送 `cb6403d`（PKGBUILD + .SRCINFO），Arch 包由固定源码 `makepkg -f` 重建、`check()` 内 CTest 10/10、隔离 pacman 生命周期通过（install/upgrade/remove，用户配置与私有词库未被触碰）。仍为预发布。
- **未做**：未做实机（Windows TSF / Fcitx5）验证——本机无法构建 TSF，Windows 侧由 PR CI 覆盖；自动化结果不等于实机兼容性验收。调研结论补充见 `docs/PINYIN_MATCHING_SURVEY.md` 第七节。

## MYS-2208 中文模式下 CapsLock 直接输入大写字母 · preview35

- Fcitx 5（`platforms/fcitx5/engine.cpp` `keyEvent`）：中文模式下 CapsLock 开启（或按下 Caps Lock 键本身）时，按键不再进入核心，原样交给应用，因此输出大写字母；已有组合先结束——已显示的拼音按原样上屏、会话清空、不学习；单独的修饰键不受影响。此前该状态位被忽略，按键仍当小写拼音处理。
- Windows：`planKey()` 在 Caps Lock 开启时本就返回 pass/finish，行为不变；新增 `test_keymap.cpp` 回归断言（空闲放行、有组合先结束、Caps Lock 键本身、单独 Shift 不结束）。
- 测试：`test_instance` 用例 15 改为规格断言（15.4–15.18）；Fcitx 10/10 CTest 本地通过；Windows 原生 CTest 由 PR CI 验证。均为自动化结果，未做真实桌面/Windows 应用矩阵实机验收。
- 发版：[v0.1.0-preview35](https://github.com/zzttzzmyswy/chengyin-ime/releases/tag/v0.1.0-preview35)（target `d2eb7ea`，PR #51；Windows EXE/deb 取自 Actions 39019430753，6/6 成功；Arch 包由固定源码 `makepkg` 重建，`check()` 内 CTest 10/10，隔离 pacman 生命周期通过；PKGBUILD 已 pin，归档 SHA256 `2e9b46c9…` 多次下载一致）。AUR `fcitx5-chengyin` 已推送 `aa11dd6`（PKGBUILD + .SRCINFO）。仍为预发布，未做实机验收。

## 迭代 I24 解码热路径 A2 整句门控 / A3 逐键增量复用（剖析优先） · 2026-10-11 已合并（PR #48，两项均不合入实现，未发版）

评审结论：通过（结论为“两项都不合入”，门槛下是正确结果）。技术负责人亲自核对：`crates/ime-core/src/`、`platforms/`、`include/`、`version.json`、`packaging/` 零改动；`first_page_baseline`（5,160 行首页摘要）、`allocations` 通过，`incremental_equiv` 的 3 个属性测试按设计标 `#[ignore]`（需 `--ignored`，不合入实现时两侧同码恒等，仅作后续重试守门）；PR CI 6/6（两个 commit 各 6/6）。认可执行方对测量缺陷的自查修正（A3 标记时序写在“键之前”、把空束计入、`bench_ab.sh` 把两侧各自成块而非逐轮交替导致同码 +25.6% 假劣化），且作废数据未再引用。
结论：A2——“存在整输入精确词”子集的整句候选进首页是 0/2582、0/4675、0/27，但 `fast_ready` 已先行挡住，门控实测跳过 0 次调用；有功状态（全规则+无精确组合）整句占首页槽位 99%+，一门控即改首页（阴性对照 `first_page_baseline` 23 行失败）；候选截断无处可截。A3——可复现迭代数为 0，按代价加权的可跳过上界仅 5.8% / 4.8% / 0.6% of wall，且需约 16 KB 内联快照而会话预算仅余 195 B。`transition` 慢路径（26.0% 调用落到字符串谓词）是下一步更有价值的方向。
后续（性能线，如要继续）：以 `transition` 字符串谓词慢路径为目标另开剖析迭代；A2/A3 不再作为候选。


**结论：A2、A3 两项均未达本迭代的合入门槛，都不合入实现；核心 `crates/ime-core/src/` 零改动。**
交付的是剖析数据、统计表、A3 设计文档、语料生成器、统计程序与首页回归基线。本节仅记录交付
事实，评审结论由技术负责人填写。

**分支** `codex/decoder-a2-a3`（基线 `main` @ `018fdee`）。`version.json` 未改，仍 preview34。

**改动面**
- 新增 `scripts/generate_prefix_corpus.py` 与 `data/eval/prefix.tsv`（固定种子 20261011，
  2,000 条由 `data/daily.tsv` 词条拼写拼接的 1~4 词输入，≤63 B，纯小写无分隔符）。
- 新增 `crates/ime-core/examples/decode_census.rs`：A2 统计（整输入精确词占比、首页整句槽位、
  门控上限、按状态的每键均值）。
- 新增 `crates/ime-core/examples/latency_scenarios.rs`：目标场景 A/B 计时（可命令行选场景）。
- 新增 `crates/ime-core/tests/first_page_baseline.rs` 与 `data/eval/first_page.txt`：
  对两套语料的**每个前缀**、两种 matching 配置，首页 9 条（文字|拼音|频次，含前缀长度）
  的 FNV-1a 摘要基线，5,160 行。
- `docs/PERFORMANCE.md` 新增「迭代 I24」一节（剖析、统计、A3 设计、阴性对照、结论），
  并在「待办：两项热路径候选」末尾标注已评估、不合入。

未改 `include/chengyin_ime.h`、`platforms/`、`data/daily.tsv`、`data/syllables.txt`、
`version.json`、`.github/workflows`。

**关键结论与依据**（完整数据见 `docs/PERFORMANCE.md`「迭代 I24」）
- 延迟几乎全在 `compute` 的边展开（`render` 仅 0.06% self）；`transition` 12,609,935 次调用中
  26.0% 落到字符串谓词慢路径。目标场景「全规则 + 无精确组合」状态占 `compute` 的 98.8%。
- **A2 不合入**：`protected_word` / `exact_available` 两个可门控状态下，`decode_alternates`
  实测被跳过的调用数为 **0**（`fast_ready` 已先行挡住），收益 0；而占整句首页槽位 99%+ 的
  「全规则 + 无精确组合」状态一经门控即改首页。把 eager 缩写趟推迟的变体已被 `diff` 证明改
  首页（`woxihuanzhongwen×4`、`womenmtj` 各 1 行）。
- **A3 不合入**：按代价加权的可跳过耗时上界只有 **5%~6% of wall**（只计非空束；含天然相等的
  空束会虚高到 50%）。决定 P99 的低位置最贵且几乎每键都变——全规则六纠错里 start 0..3 占
  `compute` 体 62.0%，其非空复用率仅 0%~16%（s0 16%、s1 12%、s2 起 0%）。同时需要一份约
  16 KB 的「上一键束快照」内联，而 `Session` 内联+堆已是 65,341 B（预算 64 KiB 仅余 195 B），
  需结构性缩减既有内联；上界低于交替 A/B 的判读区间。

**验收命令与结果**
1. `bash scripts/check.sh` → 退出 0；`python3 scripts/version.py --check` 通过且版本不变。
2. `quality_report` 普通与 `--incremental` 对 `data/eval/quality.tsv` 全部类别逐行 `diff` 为空。
3. `cargo test -p chengyin-core --test first_page_baseline` 通过（5,160 行首页摘要逐行相同）。
4. `cargo test -p chengyin-core --test allocations` 通过。
5. 同机交替 A/B（`CHENGYIN_BENCH_ROUNDS=300`，两侧各 4 轮逐轮交替）：因两项都不合入、
   两侧同码，这实际是**空实验**，量出的是判读区间——两个目标场景 P99 中位数偏差 ±1% 以内
   （`target-correction` 13,055,038→13,048,373 ns、`target-daily` 3,555,641→3,525,616 ns），
   `corpus-prefix` 因单轮离群不收敛（−28%、区间重叠）。顺带修掉 `bench_ab.sh` 第一版
   「两侧各跑成块而非交替」的缺陷（该缺陷会让同一份代码报出 +25.6% 的假劣化）。
6. `cargo clippy --workspace --all-targets -- -D warnings` 与 `cargo fmt --check` 通过；PR CI 状态见回贴。
7. 阴性对照（本地临时变体，不提交）：
   - A2：把门控放宽为「存在全输入精确词即跳过 eager 缩写趟」→ `first_page_baseline` **23 行首页摘要改变**、报 FAILED（`all-rules kong`、`touzhele`、`kongtoujingtushanghaishuimitao` 等）。
   - A3：增量复用漏掉 `matching_options` 失效条件 → `incremental_equiv` 的 `reused_state_survives_a_matching_option_change` FAILED（`angpai` 在 no-rules 下的页面被当成 all-rules 的结果返回）。

**不发版**：本卡未 bump 版本，发版由技术负责人在合并后处理。

## 迭代 I23 选词学习评估（算法 A4 评估阶段） · 2026-10-10 已合并（PR #46，仅评测与文档，未发版）

评审结论：通过。技术负责人亲自核对与重跑：核心 `crates/ime-core/src/`、`platforms/`、`include/`、`version.json` 零改动；既有 532 行评测逐行（含顺序）与 `main` 相同；`quality_corpus` 5/5；`quality_report` 复现 `learn` 48 条（`ln1;word` 与 `ln3;decay` Top-1 100%，`ln2;context` 50.0%）；生成器幂等；PR CI 6/6。认可唯一偏差：生成器改为按文件既有顺序输出（I22 之后“只追加”契约在 main 上已失效，重跑会把 44 行 `alias` 搬到开头），仅改写出顺序。
结论（详见 `docs/LEARNING_EVALUATION.md`）：调研所列“时间衰减 / 上限 / 竞争词惩罚”澄音**已具备**（`profile.rs` 的 epoch 衰减、8192 上限与命中率淘汰、`trials` 记录），无需移植 librime / libpinyin 公式；唯一真实差距是 libime 式**持久化二元上下文历史**（上下文只喂 `context_bonus` 与 `language::bonus`，不影响 profile 偏好）。判断**暂不值得做**：收益面窄且真实语料占比未核实、librime 自己也没做、代价落在 `MSWYUSR3` 新格式 / Windows-Linux 两端兼容 / 8192 上限被二元对挤占 / 隐私口径。`learn` 48 行作为回归基线保留，将来任何尝试必须把 `ln2;context` 从 50.0% 提上去且不使其余两类回退。

## 迭代 I21 Fcitx 多词库管理（附加词库列表） · 2026-10-10 已合并（PR #41，随 preview33 发版）

评审结论：通过。技术负责人亲自核对 `dictionary_loader.cpp`（停用条目不读取不校验；任一启用条目失败整体失败并保留旧词库，提示只含条目显示名与固定原因、不含路径与内容；启用条目 ≤63 与合并上限 250000 明确报错；逐文件读取后立即释放字节，峰值为单文件字节加各句柄）并重跑：`check.sh` 通过；全新构建 ctest 连续 3 次 10/10（新增 `fcitx5-dictionary-library`）；`taskset -c 0` 单核重复通过；真实 `fcitx5` 进程集合不变，`~/.local/share/fcitx5` 无 `chengyin/`、`~/.config/fcitx5/conf` 无 `chengyin.conf`；PR CI 6/6。认可执行方 5 处偏差（基础/附加错误措辞分开、启用上限 63、`Enabled` 用列表项字段、新增只读访问器、成功日志仅在落盘加载时输出）。
已知差异：按路径引用文件、无文件选择与条数显示、附加词库合计约 65,000 条上限、不支持 GBK 文本、真实配置工具界面未实测。
发版：[v0.1.0-preview33](https://github.com/zzttzzmyswy/chengyin-ime/releases/tag/v0.1.0-preview33)（target `9ac488d`；Windows EXE/deb 取自 Actions 38033988911；Arch 包固定源码重建，容器内 CTest 10/10、隔离 pacman 生命周期通过；PKGBUILD 已 pin，归档 SHA256 `af39ac80…` 两次下载一致）。仍为预发布，未做实机验收。

（以下为执行方交付记录）

分支 `codex/fcitx-dictionary-library`。**本卡不发版**：`version.json` 未改，仍为 preview32。

**改动面**：`platforms/common/dictionary_loader.{h,cpp}` 的 `request` 由「单个路径」扩展为「基础路径 + 附加条目向量」，新增受限读取的共用函数、逐条 import、`merge_all` 合并、条目名错误格式 `附加词库“<Name>”：<原因>`、以及供测试观察的 `started()`；
`platforms/fcitx5/config.h` 新增 `DictionaryEntryConfig`（Name/Path/Enabled）与 `Dictionaries` 列表选项，并入 `dictionarySources()`；
`engine.h`/`engine.cpp` 的 `loadDictionary` 带上条目列表，`setConfig` 判定「词库项变化」（路径或列表逐项不同）才重载，新增 64 项上限与合并名额上限的拒绝路径、`dictionaryEntries()`/`loadedEntryCount()`/`baseEntryCount()`/`mergedEntryCount()`/`dictionaryRequests()`/`loadedRequest()` 访问器，加载成功后记录一行 `基础 N 条 + 附加 M 个，合计 K 条`；
`CMakeLists.txt` 注册 `fcitx5-dictionary-library`；新增 `test_dictionary_library.cpp`（215 条断言）；`README.md` 的「词典配置与更新」一节重写并新增与 Windows 的差异清单。
未改 `crates/`、`include/chengyin_ime.h`、`platforms/windows/`、`version.json`、`.github/workflows`。

**关键实现说明**：
- 基础词库与附加词库是**合并**关系；空列表时行为与本功能引入前完全一致（不建 union，直接沿用基础句柄）。
- 任一启用条目失败即整体失败并保留旧词库；停用条目不读取、不校验。日志与提示只含显示名，不含路径、不含词条内容。
- 合并上限 250,000 条来自核心，`merge_all` 返回 NULL 时归因到最后一条启用条目并报「合并后超过 250000 条」，不静默截断；测试里用相同两个句柄直接调 `chengyin_dictionary_merge_all` 对拍，证明该上限是核心的真实行为。
- 核心 `merge_all` 只接受 1..=64 个句柄，基础词库占一个，因此最多 63 个条目可同时启用；第 64 个启用条目被拒绝并提示，列表本身允许 64 项。
- 内存峰值：逐个 import 后立即释放原始字节，只保留已编译句柄到合并。
## 迭代 I22 核心 ü 变体拼写 jv/qv/xv/yv 与 lve/nve（算法改进 A1） · 2026-10-10 已合并（PR #43，随 preview34 发版）

评审结论：通过。技术负责人亲自核对与重跑：`check.sh` 通过；`quality_report`（默认与 `--incremental`）在 `main` 与本分支上，**既有 9 个类别逐行完全相同**（仅新增 44 条 `alias` 行及含其的 `all/dev/test` 汇总变化；`alias` 改动前 0% → 改动后 Top-1/Top-9/可达 100%）；`variants` 与 `allocations` 测试通过；PR CI 6/6。性能由评审独立复测：13.24（i9-10900X，共享机）`CHENGYIN_BENCH_ROUNDS=300`，main 4 轮 / 分支 3 轮交替取 P99 中位数，会话类场景差 −0.0%…+1.9%，`woxihuanzhongwen + space` +4.8%（两侧区间重叠），未改动的 `Dictionary::lookup` 场景同样漂移 −19%…+9%，单轮读数有 ±20% 离群，故按中位数与区间重叠判断：未见可判定的劣化。
认可执行方对规则 2 的收窄（仅当 `l/n` 之前已是完整音节序列时才改写 `v`，否则 `nver`=女儿、`xialnver` 等既有用例回退），及学习键取规范拼写的依据；`generate_eval_corpus.py` 改为追加式以免改写已冻结的 488 行。
已知限制：`lve/nve` 一律解释为 lüe/nüe（与搜狗一致），要表示 `lv`+`e` 需键入 `lv'e`；变体仅用于查询，预编辑显示仍是键入原样；Windows 同享该核心但未做实机验证。
发版：[v0.1.0-preview34](https://github.com/zzttzzmyswy/chengyin-ime/releases/tag/v0.1.0-preview34)（target `7cd71ed`；Windows EXE/deb 取自 Actions 38051847693；Arch 包固定源码重建，容器内 CTest 10/10；隔离 pacman 生命周期因同机高负载下 Docker 守护进程无响应，改在宿主 bubblewrap 用户命名空间内以同一脚本通过；PKGBUILD 已 pin，归档 SHA256 `3c8ca424…` 两次下载一致）。仍为预发布，未做实机验收。

（以下为执行方交付记录）

分支 `codex/core-v-variants`（基线 `main` @ `64956a3`，交付前已 rebase 到 `92595df`/preview33）。
**本卡不发版**：`version.json` 未改，仍为 `0.1.0`/preview33；未改 C ABI、`platforms/`、
`data/syllables.txt`、词库来源与 `.github/workflows`。

**改动面**：`crates/ime-core/src/syllables.rs` 新增纯函数 `canonicalize`（`v→u` 两条规则的
等长改写，含单元测试）；`crates/ime-core/src/session.rs` 新增会话内定长缓冲 `canonical` 与
`canonicalized` 标志、自由函数 `query_spelling`，并把全部词库读取（游标 reset/reset_fast/
reset_tolerant、`initials_range`、`attests`、`corrected_pronunciation`、`fuzzy::*`、解码器、
历史缓存与学习键）改经该查询拼写；新增 `crates/ime-core/tests/variants.rs`（8 个用例）；
`crates/ime-core/tests/allocations.rs` 追加变体输入的逐键零分配场景；
`crates/ime-core/tests/quality_corpus.rs` 把 `alias` 计入类别门禁；
`scripts/generate_eval_corpus.py` 新增 `alias` 类并改为**追加式**生成；
`data/eval/quality.tsv` 追加 44 行（+44/−0）；`docs/ARCHITECTURE.md` 增一节规则说明；
`docs/QUALITY_BASELINE.md` 增一节前后对照。

**规则 2 的收窄（与设计的偏差，也是唯一偏差）**：设计写“紧跟 `l n` 且紧接着 `e` 的 `v`
视为 `u`”。按字面实现会改写 `nver`→`nuer`，破坏 女儿（`nv'er` 是词库中 nü 的规范写法）：
实测既有 488 条中 `typo/neighbor` 的 `xialnver`（纠错后的 小女儿）由可达变为不可达，
`combo` 由 0.4% 升至 0.6%。故实现收窄为“仅当该 `l`/`n` 之前已是完整音节序列时改写”，
`nve`/`lveduo` 仍照常改写，`nver`/`xialnver`/`lv'e` 保持原样。这是任务卡“若某条规则使既有
质量集用例变化则该规则不得合入（收窄或去掉）”所要求的收窄。

**学习键取值**：取**查询用的规范拼写**而非原始输入。依据：`refresh` 的历史道以
`row.key == 查询拼写` 判定 `accurate`（`session.rs`），`dictionary.attests` 也以查询拼写
对齐；若按原始输入记录，`jveding` 选中的行在下次输入 `jueding` 时永远查不到。这与既有
“键盘纠错后学习键”一致——纠错按原始键查询，故记原始键；变体按规范拼写查询，故记规范拼写。

**证据摘要**（同机 Intel i9-10900X / 20 核 / Arch Linux / rustc 1.98.0）：
`bash scripts/check.sh` 退出 0（25 个测试二进制全绿，含 FFI 冒烟与 CLI 查询）；
`cargo test -p chengyin-core --test allocations --locked` 通过（新增 `jvn`/`jveding`/`xvan`/
`lve`/`lvequ`/`nvedai` 逐键零分配）；`quality_report` 与 `--incremental` 两模式下既有 488 条
九个类别逐类逐字段**完全相同**（Top-1 93.4% / Top-9 98.6% / 可达 99.6% / 错误组合率 0.2%），
新增 `alias` 44 条由改动前 Top-1 0.0% 提升至 **100.0%**。

性能（同机交替 A/B×3 轮，`CHENGYIN_BENCH_ROUNDS=1000`）：20 个场景中**没有任何场景的 P99
前后差超过其自身轮间波动**（轮间极差占中位数 16%–61%，前后差 0.1%–42%，无一例外被噪声淹没）。
弱工具校验：32 个基准输入串**没有一个含 `v`**，故本次改动在全部被测按键上都走 `memchr`
快路径直接返回原切片；`demo.lookup` / `synthetic.lookup` 调用的是未改动的
`Dictionary::lookup`，其 P99 仍在 −8.4%/+4.8% 间摆动，与改动无关。本机为共享开发机，
单轮数据不可用作劣化判据。

## 迭代 I20 Fcitx 中/英文模式与中文标点（Shift 切换、状态栏动作、配置项） · 2026-10-10 已合并（PR #39，随 preview32 发版）

评审结论：通过（评审中删除一处遗留的调试日志 `DBG-ACT`，每次激活输入法都会写一条 WARN）。技术负责人亲自核对与重跑：`check.sh` 通过；全新构建 ctest 连续 3 次 9/9（含新增 `fcitx5-mode-punctuation`、`fcitx5-punctuation-parity`）；`taskset -c 0` 单核重复通过；真实 `fcitx5` 进程集合不变，`~/.local/share/fcitx5` 无 `chengyin/`；PR CI 6/6。认可执行方 4 处偏差（无组合标点走 Windows 的独立标点动作、不额外判 Shift、`'` 有组合时交给核心保持音节分隔、保存设置时重播种标点开关）及切换时“丢弃组合”的依据（`platforms/windows/service.cpp:1190,1224-1227`）；标点映射由 CTest 与 Windows 头逐字符对拍。
已知差异：无切换提示窗；Ctrl+Space 由 Fcitx 全局控制；状态栏动作与配置工具界面、真实桌面未实测。
发版：[v0.1.0-preview32](https://github.com/zzttzzmyswy/chengyin-ime/releases/tag/v0.1.0-preview32)（target `dea0779`；Windows EXE/deb 取自 Actions 38024810062；Arch 包固定源码重建，容器内 CTest 9/9、隔离 pacman 生命周期通过；PKGBUILD 已 pin，归档 SHA256 `eb78e402…` 两次下载一致）。仍为预发布，未做实机验收。

（以下为执行方交付记录）

分支 `codex/fcitx-mode-punctuation`。**本卡不发版**：`version.json` 未改，仍为 preview31。

**改动面**：新增 `platforms/common/punctuation.h`（`char32_t` 版共享标点表，与 `platforms/windows/punctuation.h` 逐字符一致，由新 CTest 钉住）；
`platforms/fcitx5/config.h` 新增 `DefaultEnglish` / `ShiftSwitch`（枚举 不使用/左 Shift/左右 Shift）/ `ChinesePunctuation`，并入 `EngineSettings`；
`engine.h` 新增 `ShiftTap` 轻按状态机与 `State` 的 `english`/`punctuation`/`PunctuationState`/`ShiftTap`；
`engine.cpp` 把 `keyEvent` 改成 Windows `translate()` 的三路分流（独立标点 / 交给核心并合并提交 / 透传），
新增 `activate()`、两个 `SimpleAction`（`chengyin-mode`、`chengyin-punctuation`）与 `updateActions()`；
`factory.cpp` 传入 `Instance::userInterfaceManager()`；`CMakeLists.txt` 注册两个新测试；
新增 `test_mode_punctuation.cpp`、`test_punctuation_parity.cpp`；`test_engine.cpp` 逗号断言按新行为更新；
`test_instance.cpp` 新增 case 16（真实 `fcitx::Instance` 下的注册、状态栏分组与动作点击）；`README.md` 新增一节。
未改 `crates/`、`include/chengyin_ime.h`、`platforms/windows/`、`version.json`、`.github/workflows`。

**关键取值依据（切换时丢组合）**：与 Windows 一致，**丢弃组合**而不是提交原文。依据：`toggleEnglish()` 先调用 `unbind()`
（`platforms/windows/service.cpp:1190`），而 `unbind()` 会 `chengyin_session_reset()` 并把 `punctuation_`/`shift_` 清空
（`service.cpp:1224-1227`）——组合因此被丢掉，不会以拉丁字母形式上屏。Fcitx 侧同样先清会话再切模式（`toggleEnglish()`）。

**状态栏动作 API 版本兼容**：`SimpleAction`/`setShortText`/`setIcon`/`setChecked`/`activate`/`UserInterfaceManager::registerAction(name, action)`/
`StatusArea::addAction`/`StatusGroup::InputMethod` 均存在于 Fcitx 5.1.7（CI 的 Ubuntu 24.04 为 5.1.x），本机 5.1.23 亦一致，
没有引入需要版本宏的新接口；`activate()` 覆写是 `InputMethodEngine` 既有虚函数。`Instance::activateInputMethod()` 在调用
`engine->activate()` 前会 `statusArea().clearGroup(StatusGroup::InputMethod)`，因此两个动作在 `activate()` 里重新加入。

**与设计的偏差**：
1. 设计写“有组合时先用 `chengyin_session_process` 处理……再 `commitString` 合并”，实现按 Windows `translate()` 的真实分流落地：
   只有**有组合**时标点才随核心的提交一起写入；**没有组合**时走 Windows 的独立标点动作（直接上屏，不经过核心），
   因为 `chengyin_session_process` 在无组合时对不可打印字符返回 0，不会产出任何提交。偏差原因：完全按设计写会让无组合的标点无法上屏。
2. 设计写“非 Ctrl/Alt/Win、未按 Shift”，实现**不额外判 Shift**：Windows 的 `translate()` 判 Shift 是因为 Win32 下 Shift+';' 仍报 VK_OEM_1；
   Fcitx 的 `Key::normalize()` 已把 Shift 折进键符（Shift+';' 到达时就是 colon 键符、无 Shift 位），再判 Shift 会把冒号误判成组合键。Windows 自身也是按“已折叠后的字符”取标点。
3. 设计提到“先读 `/usr/include/Fcitx5/Core/fcitx` 确认 API”：已读；`action.h`/`statusarea.h`/`userinterfacemanager.h` 与实现一致，无需版本宏。
4. 本机 `pgrep -a fcitx5` 在测试前后输出一致（真实 Fcitx 未受影响），`~/.local/share/fcitx5` 下无 `chengyin/`。

**证据**：`bash scripts/check.sh` 退出 0；`python3 scripts/version.py --check` 通过（`0.1.0-preview31`，未变）；
全新构建后 `ctest` 连续 3 次 9/9；`taskset -c 0 ctest -R "mode-punctuation|punctuation-parity" --repeat until-fail:10` 全过；
阴性对照三处各自复现预期失败（本地临时变体，未提交）：拆开合并提交 → 单次写入断言失败；
去掉 Shift 组合作废 → 组合键用例失败；标点提交也学习 → 学习用例失败。

**未断言**：只跑无头与真实 `fcitx::Instance`；真实桌面的输入状态栏渲染、配置工具界面与多屏未验证。
不声称“Linux 中英/标点已与 Windows 完全一致”：无切换提示窗，Ctrl+Space 由 Fcitx 全局控制。


## 迭代 I19 Fcitx 选词学习持久化（`Learning` 开关 + Profile 落盘） · 2026-10-10 已合并（PR #36，squash `23ed2b9`，随 preview31 发版）

评审结论：第 2 轮通过（第 1 轮打回：CI `fcitx5-learning` I.4/I.6 依赖墙钟、陈旧会话快照会覆盖其他上下文刚学到的选词）。技术负责人亲自核对并重跑：`Engine::learn` 按 `baselineCurrent` 分流（基线落后时直接记入主档案；`ChengyinProfile` 为 `Arc`+`make_mut` 写时复制，`crates/ime-ffi/src/lib.rs:119`，不重复计数）；新增 case J（两上下文交错学习，阴性对照复现失败）、case I 改为 `flushLearning` 等终态；`check.sh` 通过，全新构建 ctest 连续 3 次 7/7，`taskset -c 0` 单核重复通过，真实 `fcitx5` 进程集合不变，`~/.local/share/fcitx5` 无 `chengyin/`；PR CI 6/6。
已知限制：单进程共享、无跨进程锁；无 GUI 清除/导入按钮（删/换 `profile.bin` 后 `fcitx5-remote -r`）；配置工具实际渲染与真实桌面未验证。
发版：[v0.1.0-preview31](https://github.com/zzttzzmyswy/chengyin-ime/releases/tag/v0.1.0-preview31)（target `7a0df0c`，含 I18 设置对齐；Windows EXE/deb 取自 Actions 38001813951；Arch 包固定源码重建，容器内 CTest 7/7、隔离 pacman 生命周期通过；PKGBUILD 已 pin，归档 SHA256 `00c82805…` 两次下载一致）。仍为预发布，未做实机验收。
未做（后续）：I-C 多词库管理；中文标点、中英切换、Shift 切换（需先判断复用 Fcitx 自带能力还是共用 Windows 逻辑）。

（以下为执行方交付记录）

分支 `codex/fcitx-persistent-learning`。**本卡不发版**：`version.json` 未改，仍为 preview30。

**结果先行**：Fcitx 5 插件接入共享核心的本地选词学习。新增 `Learning` 开关（默认开，文案同 Windows「根据选词习惯排序」），
每次中文上屏记录一次选词，同拼音候选排序随用户习惯变化，重启后保留。档案在
`${XDG_DATA_HOME:-$HOME/.local/share}/fcitx5/chengyin/profile.bin`（目录 0700 / 文件 0600）；清除=删文件 +
`fcitx5-remote -r`，导入=放回文件 + `fcitx5-remote -r`，不新增配置界面按钮。多个输入上下文共享一份内存主档案；
正在组合的会话不被改动。敏感字段不学不写。写盘在独立工作线程 + 128 槽有界队列，按键线程不做序列化与 I/O。

**改动面**：`platforms/fcitx5/config.h`（新增 `Learning` 选项，取代 `kDefaultLearning` 常量；`EngineSettings` 增加
learning 位）、`engine.h`/`engine.cpp`（主档案与 profileRevision、`applyProfile`、`learn`、
`DefaultProfilePath`、启动/重载读取、损坏档案提示、面板提示行）、新增 `platforms/fcitx5/profile_store.{h,cpp}`
（工作线程、有界队列、原子替换、有界重试）、`CMakeLists.txt`（编译新文件并注册 `fcitx5-learning`）、
新增 `test_learning.cpp`、`test_engine.cpp`/`test_settings.cpp`/`test_dictionary_reload.cpp`/
`test_default_dictionary.cpp` 改为显式注入临时档案路径与私有 `XDG_DATA_HOME`（此前会写用户真实
`$HOME`）、`platforms/fcitx5/README.md`。未改 `crates/`、`include/chengyin_ime.h`、`platforms/windows/`、
`version.json`、`.github/workflows`。

**证据**：`bash scripts/check.sh` 退出 0；`python3 scripts/version.py --check` 通过（`0.1.0-preview30`，未变）；
全新构建后 `ctest` 连续 3 次 7/7 通过，运行前后 `pgrep -a fcitx5` 输出不变（本机真实 Fcitx 未受影响），
测试只用私有 HOME/XDG 与注入的临时路径；新增 `fcitx5-learning` 90 条断言，逐条覆盖任务卡验收项。
阴性对照三处各自复现预期失败：删掉敏感检查（入口 + 学习处）→ 敏感用例 F 失败；让学习位与 `learn_commit`
忽略开关（即 I19 之前的行为）→ 开关用例 E 失败；允许覆盖损坏档案 → 损坏用例 G 失败（均为本地临时变体，未提交）。

**与设计的偏差**：学习记录取会话自身的快照作为主档案（`chengyin_session_profile`），而不是在主档案上再录一次——
否则一次选词会被计两次，而核心按命中率/trials 排序，会导致比 Windows 少一半次数就升位；这也与 Windows
`service.cpp` 的交接方式一致。因此 `profile_store` 保存的是事件队列，引擎内存档案以会话快照为准。

**未断言**：只验证无头与真实 `fcitx::Instance`；配置工具界面的实际渲染、真实桌面候选窗/多屏未验证。
不声称「Linux 学习已与 Windows 完全一致」：单进程无跨进程锁与 generation/revision 通道，无 GUI 清除/导入按钮。

## 迭代 I18 Fcitx 设置对齐 Windows（第一批：页宽/联想/模糊音/键盘纠错） · 2026-10-09 已合并（PR #34，squash `f8951ca`，随 preview31 发版）

编号说明：本迭代在 MYS-2041 中按 I17 派出，合并时 I17 已被并行的解码器优化迭代（PR #31，preview30）占用，故更名为 I18。
评审结论：通过。技术负责人亲自重跑 `check.sh`、`version.py --check`（preview29 未 bump）、全新构建后 ctest 连续 3 次 6/6（含新增 `fcitx5-settings` 与 `fcitx5-e2e`）、运行前后 `fcitx5` 进程集合不变；PR CI 6/6 通过。逐行审阅 `config.h`/`engine.cpp`：学习位取核心默认 `true`、页宽用枚举、`applySettings` 仅在空闲会话应用（BUSY 保持旧版本待下次）、面板页宽与核心页宽同源。对“只改设置不重载词典”的条件收紧（设置确有变化且路径未变）认可：避免回归“手工换同路径 TSV 后重读”。
发版：**暂不发版**——本批改动影响 Fcitx 包（deb / Arch），按发布纪律在 I-B（Linux 持久学习）合并后随 preview31 统一 bump 发版，避免一批改动多次发版；Windows 产物不受影响。
遗留：配置工具 GUI 实际渲染（分组标题）与真实桌面候选窗/数字键体验未验证，不作为已支持声称。


**结果先行**：Fcitx 5 插件的设置页从“只有词典路径”扩到本批四组与 Windows 语义、默认值一致的项——
每页候选数（`PageSize`，枚举 5/7/9，**默认由硬编码 9 改为 5**）、联想词（`Associations`，默认开）、
模糊音 11 项与键盘纠错 4 项（`Fuzzy`/`Correction` 子分组，默认全关）。保存后对运行中的空闲会话立即生效，
**活跃组合不丢键、不改组合**；只改这些设置不重载词典。

**改动面**：`platforms/fcitx5/config.h`（选项定义与“选项→匹配位”的唯一映射表）、`engine.h`/`engine.cpp`
（设置快照与版本、`State` 记录已应用的页宽与版本、`applySettings`/`synchronizeAll`、面板页宽与数字键、
`select()` 的索引上限、设置写回失败提示）、`platforms/fcitx5/test_settings.cpp`（新增，122 条断言）、
`platforms/fcitx5/test_instance.cpp`（翻页用例改为默认页宽 5 并补数字键越界断言，122 → 128 条断言）、
`platforms/fcitx5/README.md`、`platforms/fcitx5/CMakeLists.txt`（注册 `fcitx5-settings`）。未改 `crates/`、
`include/`、`platforms/windows/`；**未 bump 版本**（本卡不发版）。

**证据**：`bash scripts/check.sh` 退出 0；`python3 scripts/version.py --check` 通过（`0.1.0-preview29`，未变）；
全新构建后 `ctest` 连续 3 次 6/6 通过，运行前后 `pgrep -a fcitx5` 集合不变（本机真实 Fcitx 未受影响）。
阴性对照两处各自复现预期失败：去掉 `PageSize` 的应用 → 页宽/数字键用例失败；把模糊音映射故意错一位 →
位映射与 `zh/z` 行为用例失败（均为本地临时变体，未提交）。

**未断言**：本批只覆盖无头与真实 `fcitx::Instance`；配置工具界面的实际渲染、真实桌面的候选窗与数字键
体验未验证。学习（持久词频）、多词库管理、中文标点、中英切换与 Shift 切换不在本批。

## 迭代 I16 项目代码许可改为 GPL-3.0-or-later · 2026-10-09 已合并（PR #28，squash `c519407`，preview29）

评审结论：通过。技术负责人亲自重跑 `check.sh`、`version.py --check`（`0.1.0-preview29`）、Fcitx CTest 5/5、暂存安装后包内 `copyright` 首行为 GPLv3；逐行核对 diff，除 SPDX 头外只有许可文案、版本源与「关于」页文案，无产品逻辑改动。**评审中发现并修正**：交付的 `LICENSE` 由网页转换而来（弯引号、`©`、段落重排），不是官方原文；追加提交 `203e39d` 换成 gnu.org `gpl-3.0.txt`（ASCII，674 行，sha256 `3972dc97…`）。PR #29 统一了文档内的旧仓库名链接。
发版：[v0.1.0-preview29](https://github.com/zzttzzmyswy/chengyin-ime/releases/tag/v0.1.0-preview29)（target `c519407`，Windows EXE、Ubuntu deb 取自 Actions 37943375368；Arch 包由固定源码重建，容器内 CTest 5/5、隔离 pacman 生命周期通过；PKGBUILD 已 pin，归档 SHA256 `bfa378a7…` 两次下载一致）。仍为预发布，未做实机验收。


**结果先行**：项目自有代码许可由 MIT 改为 **GPL-3.0-or-later**，词库与美术素材许可保持原样
（独立于代码），preview28 及更早版本仍按当时 MIT 授予、不追溯。`LICENSE` 换为 GPLv3 官方全文
（232 行，首行 `GNU GENERAL PUBLIC LICENSE` / `Version 3, 29 June 2007`）。

**版本**：任务卡要求 bump 到 preview28，但 **preview28 在任务卡创建前已被 I15 发版占用**
（`v0.1.0-preview28` tag 落在 I15 合并提交 `253e13e`，release 已发布 6 个资产）。同一版本号
不能承载两份不同内容，故改为 **preview29**，并同步 `version.json`、`version_generated.h`
与 Arch `pkgver`（`version.py --check` 通过）。已作为偏差记录在交付说明中。

**改动面**：`Cargo.toml`、`packaging/arch/PKGBUILD`（`license=('GPL-3.0-or-later')`）、
Windows 安装器 `LegalCopyright`、设置「关于」页（协议名 + 许可对话框）、`README.md`、
`platforms/windows/THIRD_PARTY.md`、`platforms/windows/README.md`、`packaging/windows/README.md`、
`platforms/fcitx5/README.md`、`platforms/fcitx5/CMakeLists.txt`、`packaging/arch/README.arch`、
`docs/ARCHITECTURE.md`、`docs/QUALITY_BASELINE.md`、`data/README.md`；首方源码文件头加
`SPDX-License-Identifier: GPL-3.0-or-later`；新增 `docs/LICENSING.md`。

**未决点**：`docs/LICENSING.md` 第 4.3 节记录 MSVC C/C++ 静态运行库的 GPLv3 兼容性——
按 GPLv3 第 1 段 System Libraries 定义（含 "a compiler used to produce the work"）与第 6 段，
Static link 的 MSVC CRT 可作为 System Library 排除在 Corresponding Source 之外，但 FSF 未就
此具体情形给出明确答复，且 Microsoft 再分发条款非自由软件许可。**该项标记为未决，不作兼容性
断言**，已按任务卡要求写明；其余随包第三方组件（Rust 运行时、NSIS zlib/LZMA、MinGW GCC、
Windows 系统组件）均给出"兼容"结论及依据。

## 迭代 I17 解码器算法级优化：`transition` miss 路径元数据预判 · 2026-10-09 已合并（PR #31，squash `0d0e363`，preview30）

评审结论：通过（目标 −30% 未达，如实记录）。技术负责人亲自重跑：`check.sh` 全绿、`version.py --check`/`--verify-bump`；`quality_report` 前后仅词库加载耗时行不同；独立编写的逐候选 dump（22 输入 × 3 context × 2 配置，共 15,066 行）前后 `cmp` 逐字节相同；阴性对照（对调 `adjacency_may_contain` 参数）使 2 条 decoder 单测与 3 条 long_input 回归失败、dump 出现 282 行差异；独立二进制 A/B 交替 3 轮（13.24 负载约 20），目标场景 P99 −25.7%/−32.6%/−31.6%（开发方低负载 −24.7%/−22.0%/−24.2%），故按 **约 −22%～−33%** 记录，不声称达到 −30%。非目标场景个别亚毫秒项 P50/P99 波动在高负载下为噪声（`shi`+20 页单独交替复测无系统差异）。
发版：[v0.1.0-preview30](https://github.com/zzttzzmyswy/chengyin-ime/releases/tag/v0.1.0-preview30)（target `0d0e363`，Windows EXE、Ubuntu deb 取自 Actions 37962960103，6 作业成功；Arch 包由固定源码重建，容器内 CTest 5/5、隔离 pacman 生命周期通过；PKGBUILD 已 pin，归档 SHA256 `7e36a9fe…` 两次下载一致）。仍为预发布，未做实机验收；仍未达单键 P99 ≤ 0.5 ms，不声称尾延迟达标。
**版本说明**：任务卡写 preview29/I16，但二者已被许可迭代（PR #28）占用，开发方改记 I17/preview30，评审认可。

**结果先行**：目标场景（全规则六纠错/长串逐键）P99 三轮结果见 `docs/PERFORMANCE.md`
I17 一节末表；**未达任务卡的 −30%，也仍远高于单键 P99 ≤ 0.5 ms 的预算**，
如实记录，不修改场景定义。

**剖析**：只剖析尾键（P99 样本所在）后，self 占比 `transition` 30.3%、`compute` 25.1%、
`language::bonus` 14.7%、`Dictionary::entry` 11.7%；`transition` inclusive 61.1%。
插桩实测调用来源：`matches_tolerant` **97.8%**、词法分支 2.2%；`bonus > 0` 仅 0.003%、
`attests_boundary` 命中 1.6%。

**改动**（输出不变）：新增 `EntryMeta`（首/末码位 + 代词/`的`/语气词/`不` 标志）与两处
字符对闸门（`AdjacencyFilter` 64 KiB 位图、`language::pair_may_match` 105 对有序表），
使 `!lexical && !frame` 的分支**完全不访问字符串池**即可定论，覆盖真实调用的 92.3%。

**正确性**：逐候选 dump（2805 行）基线与本分支逐字节相同；新增「快路径 vs 慢路径」
对照测试（关掉元数据快路径逐候选比对，16 组输入 × 2 种 flag）；`quality_report`
除词库加载耗时行外逐行相同；零按键分配与 64 KiB 会话上限保持。

**过程记录**：快路径初版把 `adjacency_may_contain` 参数写反，逐候选 dump 立即不等，
修正后恢复全等 —— 该对照测试即为长期守住此项。

## 迭代 I15 全规则长串逐键尾延迟：剖析优先、常量开销优化 · 2026-10-09 已合并（PR #26，squash `253e13e`，preview28）

评审结论：通过（性能目标未达成，如实收下）。技术负责人亲自重跑 `check.sh`、`version.py --check`（`0.1.0-preview28`）；`quality_report` 在基线 `0665ac5` 与本分支输出逐行相同（仅词库加载耗时不同）；独立复现阴性对照（把预过滤改为按 `code^1` 查精确集合 → `prefiltered_index_agrees_with_a_plain_set_on_every_encoding` 与 `boundary_attestation_matches_a_direct_encoding_oracle` 失败，11 passed / 2 failed）。基准在 13.24 共享开发机上基线/本分支二进制交替执行 3 轮，全规则长串逐键 P99：第 1 轮 33.6→17.7 ms（两端负载不等，不作结论）、第 2 轮 21.9→17.9 ms（−18.6%）、第 3 轮 18.9→15.2 ms（−19.3%）；负载 4–20，受后台进程影响大。结论与开发方一致：约 −16%~−19%，**未达 −50%，也远高于 ≤0.5 ms 目标**，不声称达标；范围仅共享核心，不含 TSF/IPC/UI。
后续方向（下一迭代候选）：`Decoder::transition` miss 路径（inclusive 70.7%）与 `compute` 逐 start DP 的算法级改造，如 `bonus` 按 `(context 后缀, 首字节)` 预计算、减少逐 start 重复前缀展开；须同样守住质量零回退。
发版：preview28，见 Releases；Arch 包由固定源码 `253e13e` 重建（PKGBUILD 已 pin），隔离 pacman 安装/升级/重装/卸载通过。


**结果先行**：目标场景三轮 P99 分别为 19.07→15.92 ms（−16.5%）、
18.29→15.49 ms（−15.3%）、20.68→17.30 ms（−16.4%），三轮一致；
P95 降幅相近，其余四个基准场景 P99 亦为 −15% 至 −18%，无一场景回退。
**未达到任务卡的 P99 −50%**，也仍远高于性能预算的单键 P99 ≤ 0.5 ms；如实记录。

**剖析（perf，13.24 / i9-10900X / `data/daily.mswydict` 184,173 条）**：
`Decoder::transition` self 32.2%、inclusive **70.7%**；`Decoder::compute` 22.7%；
`language::bonus` 11.6%；`Dictionary::entry` 10.5%；`SipHash hash_one::<&u128>` 8.5%
（全部来自 `boundary_words`）。

**两条否证结论（避免了下一次走弯路）**：

- `transition` 每轮 978,419 次调用对应 537,871 个 distinct `(left,right)`，冗余仅 1.8×；
  128 槽 memo 的 15.3% 命中率是容量上限而非缺陷。
- 编译期变体对照（表大小 128→65536、索引哈希换全域混合）P99 全落在 18.5–19.0 ms，
  **扩大或改良 memo 零收益**，故本批未动 memo。

**改动**（均不改变任何输出）：

1. `boundary_words: HashSet<u128>`（SipHash）→ `BoundaryIndex`：64 KiB 位图预过滤
   （19,196 键置位 18,825 位，误判率 3.6%）+ 同键快速哈希精确集合；无假阴性可能。
2. `language::bonus(context, …)` 从 `Decoder::compute` 的逐 rank 循环内提升到循环外（两处）。
3. `estimated_heap_bytes` 同步改用 `BoundaryIndex::heap_bytes`（共享词库堆 +64 KiB）。

**正确性**：8 组输入（含 64 字节长串）优化前后逐页每候选 `text|pinyin` **104 行全等**；
新增 `tests/long_input.rs`（5 条）与 `dictionary.rs` 内 oracle 单元测试
（对全部 19,196 个编码及 4 种扰动比对成员判定）；零按键分配与 64 KiB 会话上限保持。
详见 `docs/PERFORMANCE.md` 的 I15 一节。

## Fcitx5 真实守护进程端到端（上屏断言）纳入 CTest I14 · 2026-10-09 已合并（PR #24，squash `c655111`）

评审结论：通过。技术负责人亲自重跑 `check.sh`、`version.py --check`、全新构建后 ctest 连续 3 次（5/5，含 `fcitx5-e2e`）、运行前后 `pgrep -a fcitx5`/`pgrep -a Xvfb` 集合不变（MYSWY 的真实 Fcitx PID 未受影响）；独立复现阴性对照 2 处（词库不含 `ni'hao` → 场景 3 超时、退出 1；暂存目录去掉 `addon/chengyin.conf` → “did not load the staged chengyin plugin”、退出 1）；`PATH` 屏蔽后输出 `SKIP: missing host dependencies` 并退出 77。未改产品代码，未发版（仍 preview27）。

I13 遗留的唯一阻塞——真实守护进程链路的上屏文本回收——已解决，`fcitx5-e2e` 已注册进 CTest，
模块 CTest 由 4/4 变为 **5/5**。

**选路**：改用框架自身的 D-Bus 前端，不再走 XIM。`org.fcitx.Fcitx.InputMethod1.CreateInputContext`
建立真实输入上下文，`org.fcitx.Fcitx.InputContext1.ProcessKeyEvent` 送按键，上屏文本经该对象的
`CommitString` 信号取回。这条链路同样经过真实守护进程 → 真实 `InputMethodManager` → 真实插件，
但不需要 X 服务器、不需要窗口管理器，因此 `e2e.sh` 不再启动 Xvfb、不再用 `xdotool`，也不再依赖
libX11 与 `xterm`。I13 试过的 XIM 方案（XFilterEvent 全事件、回调式/Root 式 style、`XNFocusWindow`、
MapNotify 后取焦点、先注入再激活）全部作废并已从脚本删除。

**改动**：`platforms/fcitx5/e2e_client.c` 重写为 GIO D-Bus 客户端（原 XIM 客户端删除）；
`platforms/fcitx5/e2e.sh` 改为私有 HOME/XDG + 私有 session bus + 真实 `fcitx5` + D-Bus 客户端，
3 个场景各由客户端自己断言；`platforms/fcitx5/CMakeLists.txt` 注册 `add_test(fcitx5-e2e)`，
`SKIP_RETURN_CODE 77`、`TIMEOUT 120`，客户端链接 `pkg-config gio-2.0`。**未改产品代码，未 bump 版本。**

**三个场景**（词典为脚本自造 TSV，经 `conf/chengyin.conf` 指定；`ni'hao` 词条两条，第二条为 `拟好`）：
`nihao`+空格 → 收到 `你好`；`nihao`+Esc → 无上屏；`nihao`+`2` → 收到 `拟好`（证明数字键到达插件
候选列表而非应用）。客户端不写固定长 sleep：每个键送入后轮询守护进程回报的 `UpdateFormattedPreedit`，
确认该键已到达引擎才送下一个；终止键也在完整组合可见之后才送。每个阶段有独立超时，失败时报出
是哪一步没发生并附当时的预编辑与上屏计数。

**验证**（13.24，Fcitx 5.1.23）：`scripts/check.sh` 全绿；`python3 scripts/version.py --check` 全绿；
`ctest --test-dir build/fcitx5 --output-on-failure` 5/5 通过，连续 3 次均通过且运行前后
`pgrep -a fcitx5` / `pgrep -a Xvfb` 进程集合不变（本机 MYSWY 的真实 Fcitx 未受影响）。

**阴性对照 2 处**（本地临时变体，未提交）：① 暂存目录去掉 `chengyin.conf` → 守护进程报
`Group Item chengyin in group Default is not valid. Removed.`，脚本以 “did not load the staged chengyin plugin”
失败退出 1；② 词库 TSV 换成不含 `ni'hao` 的内容 → 场景 1 收到原样 `nihao`、场景 3 超时无上屏，
脚本以两条断言失败退出 1。

**依赖跳过**：`PATH` 屏蔽 `fcitx5`/`dbus-daemon`/`cmake` 后输出
`SKIP: missing host dependencies: dbus-daemon fcitx5 cmake` 并以退出码 77 结束。

**已知限制**：这是自动化无头结果，**不等于**真实 X11/Wayland 桌面的候选窗、光标定位与焦点行为
已通过，不作为桌面兼容性声称。本路径验证的是 D-Bus 前端；XIM 与 GTK/Qt 应用内协议仍未覆盖。


## Fcitx5 适配层真实 Instance 回归与守护进程端到端 I13 · 2026-10-09 已合并（PR #22，squash `633327b`）

评审结论：第 1 层通过；技术负责人重跑 `check.sh`、`version.py --check`、ctest 3 次（4/4）、进程集合不变，并独立复现 3 处阴性对照（去敏感保护→5 条失败；去 `select` revision 判断→12.4/12.5 失败；`clear()` 不重置会话→多条失败）；缺 testing 模块时以 `CMAKE_DISABLE_FIND_PACKAGE_Fcitx5ModuleTestFrontend=ON` 模拟，仅跳过且其余 3 项通过。第 2 层降级收下（XIM 脚本入库、未注册 CTest），由 I14 改走 D-Bus 前端后解决并已注册。未改产品代码，未发版（仍 preview27）。

新增**真实框架集成测试** `platforms/fcitx5/test_instance.cpp`
（CTest `fcitx5-instance`）：启动真实 `fcitx::Instance`，由框架按 addon 配置加载
chengyin 插件与 `testfrontend`/`testim`，键盘事件经 `TestFrontend::sendKeyEvent`
进入 `InputMethodManager` 路由，覆盖注册与激活、组合/候选/数字选词/翻页、编辑键、
修饰键与释放事件、双输入上下文隔离、敏感字段、输入法切换、失焦与重置、鼠标选词
（含陈旧候选 revision 保护）、超长输入上限、词库热切换，以及大写/Caps Lock 现状快照，
共 126 条断言。测试自造 TSV 词库并经 `conf/chengyin.conf` 注入，`SKIP_FCITX_USER_PATH`
使所有用户目录为空，不读不写用户配置、词库与输入历史。缺 testing 模块时 CMake `QUIET`
查找失败即不注册该测试（Debian/Ubuntu 部分 `libfcitx5core-dev` 情形）。

新增**真实守护进程端到端脚本** `platforms/fcitx5/e2e.sh` 与 XIM 客户端 `e2e_client.c`：
私有 HOME/XDG、私有 session bus、`Xvfb -displayfd`、真实 `fcitx5` 守护进程 + 暂存安装的
插件 + 真实 XIM 连接，`xdotool` 经 XTEST 注入按键；只结束本脚本启动的 PID，不使用任何
`pkill fcitx5`/`pkill Xvfb`。**该层未达成可断言的端到端上屏**：在 13.24 上守护进程确实加载
chengyin、XIM 前端接管按键、`fcitx5-remote -s chengyin` 可切到插件（此时守护进程内
`Engine::keyEvent` 实测逐键触发），但本机自建 XIM 客户端未能把上屏文本回收到进程内，
`xterm` 因缺位图字体无法起窗，故 3 个场景断言未通过。脚本已注册进 CTest 之前被暂时
注释，避免纳入一个已知失败用例；阻塞点与已尝试做法见脚本头部注释与交付评论。

验证：`scripts/check.sh` 全绿；`python3 scripts/version.py --check` 全绿（未改产品代码，
不 bump 版本）；模块 CTest 4/4 通过（新增 `fcitx5-instance`）。阴性对照 3 处各自复现预期失败
（去敏感字段保护→5 条失败；去 `select` 的 revision 判断→2 条失败；去掉 `clear()` 的会话重置
→多条失败），还原后恢复全绿。均为自动化结果；真实桌面 X11/Wayland 兼容性未验证，不作声称。


## Arch Linux 原生安装包与默认完整词库 I12（preview27，已发版）· 2026-10-08

PR #20（squash `7414c4f`）已合并；[v0.1.0-preview27](https://github.com/zzttzzmyswy/chengyin-ime/releases/tag/v0.1.0-preview27) 已发布，含 Arch 原生包、PKGBUILD、README.arch、Windows x64 EXE、Ubuntu deb 与 SHA256SUMS。
负责人亲自重跑核心检查、版本检查、源码 Fcitx CTest 3/3、固定源码归档 makepkg、隔离 pacman 生命周期及校验和，均通过；交付包在 bubblewrap 内真实加载 Fcitx 插件，词库存在/缺失正负对照通过。
Windows/deb 资产来自 CI 37735992088（源码 `1cb9d3d`，六项检查通过），Arch 源码 pin 为 `de47825`；产品源码与合并树一致。当前 deb 仍默认演示词库，本轮完整词库默认接入适用于 Arch 包及显式开启 `CHENGYIN_PACKAGED_DATA` 的构建。

新增 `packaging/arch/PKGBUILD`：从固定 revision 的源码归档重建 `fcitx5-chengyin-0.1.0.preview27-1-x86_64.pkg.tar.zst`（原生 Arch x86_64，不转换 deb）。

默认词库：`EngineConfig` 现在把「随包安装的完整词库路径」作为选项默认值，`reloadConfig()` 也以它为种子，因此从未写过
`conf/chengyin.conf` 的新用户直接加载 `/usr/share/chengyin/daily.tsv`（184,173 条）；用户显式填写的路径仍优先，清空则
回退 98 条演示词库；默认路径不可用时保留当前词典并在日志/提示报错，不静默换词库。该路径由 `CHENGYIN_PACKAGED_DATA`
一个开关同时决定「安装什么」和「编译进去什么」，并有 CMake 断言防两者漂移。
`CHENGYIN_DEFAULT_DICTIONARY_PATH` 必须是 `PUBLIC` 编译定义：默认实参声明在 `engine.h`，`factory.cpp` 才是插件的调用点，
原先若是 `PRIVATE` 则插件仍编译成演示词库默认值（本轮实测到该缺陷并修正）。

验证：`scripts/check.sh` 全绿；`python3 scripts/version.py --check` 全绿（新增 Arch `pkgver` 与 `version.json` 一致性检查）。
Arch 容器（Fcitx 5.1.23 / GCC 16.2.1）内 `makepkg` 成功，`check()` 跑模块 CTest 3/3，生成
`fcitx5-chengyin-0.1.0.preview27-1-x86_64.pkg.tar.zst`（2,553,313 B，SHA256 `6f6096b58749d63f309ab0dd49c81ec86f1b81c6b144336186f462cf57f41898`）；
`pacman -Qip`/`-Qlp` 可读，30 个文件全部由包管理器跟踪，`ldd` 无 not found，二进制内无 runtime-local 路径。
真实 Fcitx 守护进程（Xvfb）加载已安装插件，`fcitx5-diagnose` 列出 “Chengyin IME 0.1.0”，把 `daily.tsv` 移走后同一进程报
`无法打开词典文件`，移回后无告警——正负对照成立。`scripts/test_arch_package.sh` 在隔离 `pacman --root` 中实测安装、
重装、升级、卸载与清单，用户配置与自建词库均保留（有意 `-dd` 跳过依赖解析）。
均为自动化结果；桌面实机兼容性（X11/Wayland、候选窗、多屏）待 MYSWY 验收，未声称已通过。

## 中英文切换光标提示 I11（preview26，已发版）· 2026-10-08

PR #18（squash `c9ffaf5`）已合并到 `main`；release [v0.1.0-preview26](https://github.com/zzttzzmyswy/chengyin-ime/releases/tag/v0.1.0-preview26) 已发布（target `c9ffaf5`，含 Windows x64 安装 EXE、Fcitx5 deb 与 SHA256SUMS）。
新增 `platforms/windows/mode_hint.{h,cpp}`：切换中/英文时在文本光标附近显示约 0.9 秒的「中」/「英」提示，随后自动隐藏。窗口为 `WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT`，不激活、不改变前台窗口、点击穿透；不抢焦点、不做阻塞或 COM 调用，线程模型与候选窗一致（TSF 线程内创建与销毁）。
用户主动切换的四个入口（左 Shift 单击、Ctrl+Space（TSF 保留键与键翻译两条路由）、语言栏按钮、OPENCLOSE / 转换模式外部切换）全部汇入唯一 `Service::notifyModeChanged()`，一次切换只弹一次；启动、焦点切换、`defaultEnglish` 初始化与 `english_=false` 重置均不弹。
定位复用候选窗的光标矩形来源（组合锚点 → 系统光标 → 输入视图角）与 `placeCandidates` 的翻边规则，越界时翻到光标上方并保证完全落在工作区内；尺寸随 DPI 缩放，取色沿用 `palette()`/`drawThemeSurface`。
新增 `Preferences::modeHint`（默认 true，`preferences.ini` 读写、`validPreferences`、设置页「切换中/英文时在光标附近显示提示」复选框）；旧 `preferences.ini` 缺该键按默认 true 加载，不重写用户文件。
新增原生 CTest `windows_mode_hint_test`（第 9 项）覆盖提示文字与目标模式一致、计时到期隐藏与再次切换重置、`modeHint=false` 不显示、旧配置缺键迁移、不可激活与不改前台、屏幕边缘翻边；`chengyin_probe --edits` 增加四个入口与"组合/失焦立即隐藏"的服务级断言。
验证：`scripts/check.sh` 全绿；PR #18 的 CI 6/6 全绿（Actions 37654230298），合并后 `main` 的 CI 6/6 亦全绿（Actions 37655651999，target `c9ffaf5`），`windows-tsf` 原生 CTest 9/9（含新增 `windows_mode_hint_test`）与隔离安装生命周期（安装/升级/回滚/卸载）均通过。本地 MinGW/Wine 下通过 `windows_mode_hint_test`（新增）、`windows_ui_test`、`windows_settings_test`、`windows_update_test`、`windows_com_probe`、`chengyin_probe --edits`（含新增服务级断言）。三项与本次改动无关的既有本地环境差异（改动前后表现一致，均已实测确认）：`windows_key_test` 的 skin 图元断言与 `windows_skin_test` 的 `self-contained skin round trip` 在 Wine/GDI+ 下失败，`windows_live_test` 的跨进程子进程断言在 Wine 下失败。三项均以仓库 GitHub Actions（Windows 2022 + MSVC，已全绿）为准。均为自动化结果；真实应用（记事本、浏览器、Office、多屏、高 DPI）的显示位置需 MYSWY 实机验收，未声称已兼容。

## 项目标识改名 I10（preview25）· 2026-10-07

PR #16：项目英文标识 `myswy` → `chengyin`（crate、C ABI 符号与 `chengyin_ime.h`、构建产物、安装器、deb 包名 `fcitx5-chengyin`），仓库改名为 `zzttzzmyswy/chengyin-ime`。行为不变；CLSID/profile GUID 不变。
升级兼容：安装器识别 preview24 旧注册表键/安装目录/旧布局并迁移，旧用户数据目录 `MyswyIME` 可读取，`.myswyuser` 旧备份仍可导入；词库格式魔数 `MSWYDICT` 保持不变。
验证：`scripts/check.sh` 全绿；CI 6/6（含 windows-tsf 原生 CTest 与安装生命周期）。release v0.1.0-preview25 资产取自 main `7e2caac` 的 CI artifact。均为自动化结果；preview24 用户经旧仓库 URL 重定向自动更新的效果待 MYSWY 实机确认。

## Fcitx5 跨版本兼容 I08 · 2026-10-07

PR #13：修复 Fcitx ≥5.1.13 下 `fcitx::StandardPath` 未声明导致插件无法编译；按 CMake 解析的 `Fcitx5Core_VERSION` 选择 `StandardPaths`（≥5.1.13）或 `StandardPath`（<5.1.13）。
实测 Fcitx 5.1.7（Ubuntu 24.04）/5.1.12（Debian trixie）/5.1.23（Arch）构建 + CTest 2/2；`-Werror` 未放宽；`scripts/check.sh` 全绿；PR 的 fcitx5/windows-tsf CI 通过。
设计文档遗留的 `Found 0 input method(s)` 判定为探针未安装 `inputmethod/chengyin.conf`，`cmake --install` 后 IM 注册通过。
遗留：新版 Fcitx（Arch 容器）CI 矩阵作业补丁因 token 缺 `workflow` scope 未入库，待有权限凭据应用。均为自动化结果，未做 Fcitx 实机会话验收。

## 预设词库翻倍 I05 · 2026-10-07

PR #9：内置词库 87,540 → 184,173 条（2.10×），`.mswydict` 25.7 MiB，未改 v2 格式与 250,000 条 / 64 MiB 上限。
新增来源 THUOCL（MIT，70,276 条）与 phrase-pinyin-data `pinyin.txt`（MIT，26,357 条），固定修订与许可原文在 `data/sources/`；排除 rime-essay（LGPL-3.0）。
新词权重 1，并受“不抢既有首选/不遮蔽模糊音键/须有词频证据”三条准入规则约束；200 条随机抽样无词频证据 0/200。
同命令 `quality_report` 前后对照：全部/dev/test 的 Top-1、Top-9、可达、错误组合率完全一致。词库加载 120→358 ms（启动一次性），日常逐键 P50 137→162 µs。
合并后 main 的 windows-tsf 因 `test_settings.cpp` 写死旧条数（87541）失败，随 preview24 修正。自动化结果，Windows 实机体感待 MYSWY 验收。

## 长拼音分段输入学习完整词组 · 2026-10-06

`crates/ime-core/src/session.rs` 增量模式原先每段上屏后 `learn_commit()` 即清空 `learning_key`，只学到单段，长拼音经分段选词后不会学到合并后的完整词组。
现新增 `PhraseBuffer` 累计同一次组合内各段的拼音与文本；组合在最后一段完成上屏时标记 `pending`，宿主确认写入后 `learn_commit()` 在同一次调用内额外 `record_selection(完整拼音, 完整词组)`，返回值语义不变（仍表示是否有学习成功）。
取消 / Esc / 中途清空 / 非汉字上屏 / `learning_enabled=false` 均不学习；超过 `MAX_INPUT_BYTES`、`MAX_TEXT_BYTES` 或非汉字时整句放弃，不截断出错配键值；内存仍计入 64 KiB 上限。
被学习行也可作为收尾分段（第二次及以后输入走该路径），同样累计。非增量（分段暂存）模式原路径已通过测试确认会学到完整词组，仅补回归。
新增 `crates/ime-core/tests/phrase_learning.rs` 7 项；`scripts/check.sh` 全绿（fmt、Clippy -D warnings、全工作区测试、Release、C ABI smoke、CLI）。

## 质量优化 I04（未发版） · 2026-10-06

PR #7：跨音节换位（`guan'ai` 敲成 `guaani`）召回恢复；词库未按所敲键收录的合成组合不再抢首位。
同命令 `quality_report` 复测（全部 488 / test 244）：全部 Top-1 92.0%→93.4%、Top-9 97.7%→98.6%；
fuzzy Top-1 76.1%→79.5%、错误组合率 3.4%→0.0%；typo Top-1 83.8%→88.8%、可达 93.8%→98.8%；
test Top-1 91.4%→93.4%；其余类别不变。标注集未改。`fuzzy` 基线中约 18/21 条 miss 为“所敲串本身有常用词”，
并非排序缺陷（见 I04 评审）。延迟仅做同机同轮 A/B，未声称尾延迟达标；本项为自动化结果，非实机兼容验收。

## preview23 准确整句与前缀保护 · 2026-10-06

见 WINDOWS_PREVIEW23_TASKLIST。用户输入 xianzaikaishiba 在键盘纠错开启时被“想再开时报”等多词局部纠错组合抢占。
新增准确句末语气词连接、整句纠错总预算与规范拼音校验；立即分段保护准确多音节词组前缀。
四 flags 首选“现在开始吧”，同样修复明天开始吧/我们现在开始吧等，第一页保留“现在开始”；选中只消费13字节，ba继续匹配。
完整词语模糊召回保留；自造词库、高频错误组合、上下文、默认/staged与立即上屏、助词终止位置均有回归。
102 Rust Release、fmt/Clippy、零按键分配/64KiB、MSVC C ABI、8/8 Windows CTest（38.61s）通过，
含TSF host UI准确整句/前缀接受与取消余音节不丢已上屏文字。
独立488条集，在旧/新 Windows立即分段配置下总体/分类/半集指标一致：Top1/Top9/可达92.0%/97.7%/98.8%。
评测集保持不变。
本机交付 chengyin-windows-x64-0.1.0-preview23-msvc.exe，5135063 bytes，SHA256 `628a33c65c765c74a11edd6c9870cb6ff3ca16c9068111f6b2fceeb58f44e126`。
PE/7-Zip/全负载SHA/COM/生产字节一致/22项许可与插画署名CRC通过，已复制主目录。
源码 `2fc0fa3` 的 [Actions 37453639077](https://github.com/zzttzzmyswy/chengyin-ime/actions/runs/37453639077) 六作业成功，含 Windows 隔离安装、升级、回滚、卸载。
个人安装/设置/学习未改，真实宿主/混合DPI仍待E，D其余优化继续。

## preview22 Q 版大肥鱼与准确结构组句 · 2026-10-06

见 [本批清单](WINDOWS_PREVIEW22_TASKLIST.md)。用户授权本地裁切、去背景后，已替换为指定设定图正面全身形象；
主题 ID 12 保持，插画来源与权利说明随安装包保留。
准确 A/不A、A不/A 和多字词＋“的”得到词典锚定的组句支持；
`kaibukai / diannaode / shoujide` 空历史、关闭/全开匹配时首选分别为“开不开 / 电脑的 / 手机的”。
准确句可用时抑制猜测生成句；完整拼音的纠错/缩写组句不扩张音节数，词库模糊词及分段选词仍保留。
合并 main 至 0b2ae4b：B 学习 revision/重试、C 词库加载恢复/一次合并、D 独立评测基线保留。
版本由 version.json 统一生成，CI 安装测试包名也动态派生；模拟 bump 检查通过。
488 条独立标注集本机重放：Top-1 92.0%、Top-9 97.7%、200 页内可达 98.8%，与 I03 基线一致；
测试半集 244 条 Top-1 91.4%，整词/单字类别首选均 100%。此集未覆盖所有自然输入。

96 Rust Release、fmt/Clippy、零按键分配/64 KiB、MSVC /W4 /WX C ABI、8/8 原生 CTest（31.04 s）通过。
全身插画横纵候选和五档 DPI fixture 已核对。旧 preview21 GDI+ 全局退出停滞由实际线程栈证实；
新图片资源仅存 RGBA 与有界 DIB，GDI+ 在调用内结束。200% DPI fixture 坐标与测试进程 TIP 隔离也已修正。
五条结构输入、全部匹配规则、4100 个逐键＋可见标注样本，核心 P50/P95/P99 = 261.9/4994.4/7234.7 µs；
192 DPI 全身皮肤暖重绘为 841.8/1079.0/1337.1 µs，GDI 对象 15→15。口径见 PERFORMANCE。

交付 `chengyin-windows-x64-0.1.0-preview22-msvc.exe`，5104648 bytes，SHA-256
`110e733b16b1a7a1ef77de40abde114988a66d52ba93b118e6491e2242a6786c`，已复制至主工作目录。
PE、7-Zip、全部负载 SHA-256/COM、三生产二进制一致、22 项运行时许可 CRC 与插画署名包校验通过。
证据见 tasklist。个人安装/设置/学习未改；真实升级宿主、物理混合 DPI 和 review D 优化与 E 继续保留；B/C/D 基线已合并。
源码 `40fec9d` 的 [Actions 37445555758](https://github.com/zzttzzmyswy/chengyin-ime/actions/runs/37445555758) 六作业全部成功，含 Windows 隔离安装、升级、回滚、卸载。

## preview21 候选皮肤系统 · 2026-10-06

按用户新需求重新开启主题开发，分支 `codex/theme-skins`；见 [任务清单](WINDOWS_PREVIEW21_TASKLIST.md)、[皮肤指南](SKINS.md)。
系统/白/黑之外，新增青瓷枝叶、夜航星图、深蓝来信 Q 版鲸鱼娘。主题控制面板、圆角、选中样式、装饰侧栏；
文字按原字号排版，空间不足时隐藏装饰，可手动关闭。高对比度优先系统配色。
支持最多 64 个自定义 .cyskin 收藏、导入/导出、PNG 插画、配色、圆角/留白/纹样编辑，预览后应用。
包体/图片有界，主要/次要/纠错文字对比度校验；图片与布局配置作为快照加载，不在按键或绘制时读文件。
缩放图片使用最多四项有界缓存；同一自定义 ID 更换图片或关闭装饰时，活动候选几何同步刷新。
旧 3–5 主题继续迁移系统，新标识 10–13 不复用已删除角色主题。

最终直接采用用户指定 https://treapgogo.github.io/deepseek-whale-girl/ 网站的透明 Q 版头像，字节保持；来源说明随源码和 THIRD_PARTY 保留。
最终素材下 86 Rust Release、MSVC /W4 /WX C ABI、8/8 原生 CTest（24.89 s）及六主题横纵截图/五档 DPI 模拟通过。
候选窗口 300 次暖重绘，鲸鱼娘 P50/P95/P99=524.2/696.9/983.2 µs；GDI 对象稳定，详见 PERFORMANCE。
交付 `chengyin-windows-x64-0.1.0-preview21-msvc.exe`，4628751 bytes，SHA-256
`1a701b8f1f342effc87636062637c9d510fd8dd291baaf5d6e25cac500fd07c5`，已复制至主工作目录。
PE、7-Zip、全负载 SHA-256、COM、三二进制逐字节一致、测试通知隔离与 21 项运行时许可 CRC 校验通过。
证据 `build/native-test-preview21.txt`、`tests-release-preview21.txt`、`abi-test-preview21.txt`、
`ui-preview21/`、`skin-paint-bench-preview21.txt`、`package-verify-preview21.txt`、`delivery-preview21.json`。
preview21 源码 9a005e5 的 [远程 CI 37386348117](https://github.com/zzttzzmyswy/chengyin-ime/actions/runs/37386348117) 已完成且成功；个人实机升级仍单独验收。
没有修改个人安装/学习记录。旧 Explorer 升级验证、物理混合 DPI、review D 优化阶段与 E 保持待办（B、C、D 基线已于 2026-10-06 合并，见 REVIEW_REPAIR_PLAN、QUALITY_BASELINE）。

## 最新：preview20 单音节与受限 TSF 激活 · 2026-10-05

见 [本批清单](WINDOWS_PREVIEW20_TASKLIST.md)。完整单音节优先准确/模糊单字历史及单字，
词语和补全继续保留；分隔、多音节、首拼和前缀上屏后的剩余输入分别解析。
受限 TSF 激活从原先直接拒绝改为内嵌词库/内存配置路径，注册 SECUREMODE 能力。
该模式不读写个人设置/词库/学习、不提供设置入口、不产生学习和上屏联想；普通路径保持。
URL/search/default、密码/private、UI-only 与 100 次交替激活回归通过。

86 Rust Release、fmt/Clippy、零按键分配/64902 bytes、MSVC /W4 /WX C ABI、7/7 CTest（31.00 s）通过；
最终 Service 修改后 COM/TSF 两项再次通过（9.17 s）。横纵 bao/shi 窗口及选字 ABI、PE/7-Zip、
完整负载 SHA-256/COM、三生产二进制一致、21 项许可 CRC 通过。
安装包 preview20，4392201 bytes，SHA-256
`6b68ee3ad027b4e25f8957d194f49529d98c1e48ecb0210329f9a18eac643b41`，复制至主工作目录。
五单音节全规则逐键/可见标注 P50/P95/P99 = 15.5/176.0/199.7 µs；长串预算仍未全部达标，见 PERFORMANCE。

已在实际 Explorer 的 WinUI 地址栏/搜索框复现旧 preview7 直接输出英文且无候选。
该进程尚未加载新 DLL；安装器提权被 Windows 返回“操作已被用户取消”，安装没有完成，
真实新版本控件验收仍待完成。当前调用进程无管理员权限，不重复触发 UAC。
明确的受限激活缺口已修复，但不能认定它是这两个实际控件的唯一原因。
下一步先完成升级后的 Explorer 双输入框验证，再回到普通学习 revision 与有界 writer 重试。

preview19 a55c97c 的 [Actions 37318044390](https://github.com/zzttzzmyswy/chengyin-ime/actions/runs/37318044390)
六作业和隔离安装生命周期通过；preview20 的远程 CI 单独追踪。

## 最新：preview19 拍照候选与旧学习保护 · 2026-10-05

任务见 [preview19 清单](WINDOWS_PREVIEW19_TASKLIST.md)。隔离 preview12、空历史、全部规则复现
无依据的“拍找、派找”等先于“拍照”；在运行的 Chrome/steamwebhelper 等确实仍加载 preview12。
preview18 已有完整词保护；本次补齐未收录旧历史累计计数可直接提权的漏洞：
须有至少三次近期命中才提权，词库可证明的旧习惯继续可用，个人历史没有清空。
`paizhao/pai'zhao` 的空历史首两项“拍照、牌照”；错拼召回、正常学习与前缀选词保持回归。

82 项 Rust Release、fmt、Clippy、零按键分配/64902 bytes、MSVC /W4 /WX C ABI 通过；
原生 7/7 CTest（22.08 s）、窗口绘制/拍照选词、三二进制和包内负载一致、PE/7-Zip/完整 SHA-256/COM、
21 项许可 CRC 通过。Debug 有一项已有测试 EXE 启动时文件占用错误，未把它算作通过，详见本批清单。
交付 `chengyin-windows-x64-0.1.0-preview19-msvc.exe`，4384807 bytes，SHA-256
`f9f460e54f372af89fa83feda5201080c24ed28cd3d7bcdb224b4385e773132b`，复制至主工作目录。
尚未安装到个人电脑；升级后完整退出重开加载旧 DLL 的应用才能使用新算法。
下一步仍优先学习跨应用 revision/有界重试，再按审查计划推进词库、性能与实装矩阵。

## 最新：preview18 代码审查修复 · 2026-10-05

原 preview8–17 的 12 个未推送提交已快进合入并推送 main `d07fe57`。
[Actions 37309334271](https://github.com/zzttzzmyswy/chengyin-ime/actions/runs/37309334271)
六作业全部通过，包括隔离安装/升级/回滚/卸载；补足下述 preview17 的远程验证记录。
审查与修复在 `codex/review-hardening`；详细结论见 [代码审查](CODE_REVIEW_2026-10-05.md)，
[修复排期](REVIEW_REPAIR_PLAN.md)、[本批清单](WINDOWS_PREVIEW18_TASKLIST.md)和[精简交接](CONTEXT_HANDOFF.md)。

本批修复显式组合声母误读、词库音节数与字数解析遗漏、尾部分隔的整词候选/学习、
学习文件代际未隔离、更新版本/包名/下载 URL 未绑定、测试配置通知干扰；补齐 a/e/o 首字母索引。
77 项 Rust、fmt、Clippy、零按键分配/64 KiB、MSVC /W4 /WX C ABI 已通过。
最终 MSVC 原生 **7/7 CTest（28.50 s）**、隔离 UI 与截图检查通过；生产三个二进制无测试通知通道。
安装包 `build/packages/chengyin-windows-x64-0.1.0-preview18-msvc.exe`，**4388187 bytes**，
SHA-256 **57604fadbb04978675cd651008b1e03e43430ee7319f5721e5d9f400ccb428a4**。
7-Zip、完整 SHA-256/COM、三生产二进制一致与 21 项许可 CRC 通过，并复制到主工作目录同路径。
证据 `build/tests-preview18.txt`、`clippy-preview18.txt`、`abi-test-preview18.txt`、
`native-test-preview18.txt`、`ui-test-preview18.txt`、`package-preview18.txt`、`delivery-preview18.json`。
截图 `build/ui-preview18/`；没有替换个人安装或使用个人历史作为 fixture。
源码 `ad84c9d` 的 [Actions 37314439254](https://github.com/zzttzzmyswy/chengyin-ime/actions/runs/37314439254) **六作业全部通过**，
包括 Linux/Windows Rust 与 ABI、MSRV、portable core、Fcitx、原生 TSF 和隔离安装/升级/回滚/卸载。
本地交付与远程 runner 交付各有自己的构建环境及摘要，不能混用哈希。

100 轮、87540 条词库，Win11 build26200 / Ryzen9950X / Rust1.99 MSVC bench：
全规则六缩写逐键 P50/P95/P99 **2.5/348.2/3147.2 µs**，最终键 **1.2/3.5/6.4 µs**；
六纠错/长串逐键 **1122.7/12380.6/15105.1 µs**。同期间旧版长串 P99 14491.7 µs，
单次差值不能证明因果或未退化，性能预算仍未满足；详见 [性能口径](PERFORMANCE.md)。
会话仍 **64902 bytes**，共享词库堆估算 **13209127 bytes**，单次加载 80.944 ms。

下一批优先解决普通学习跨应用快照同步和后台存储失败的有界重试；再处理词库失败重载、
峰值/导入规范化、版本统一、独立质量与性能基准、实装宿主/物理混合 DPI。
排期以测试门槛推进，不能用核心或模拟 TSF 检查宣布全部实机兼容。

## preview17 完整声母缩写优先 · 2026-10-05

任务见 [preview17 清单](WINDOWS_PREVIEW17_TASKLIST.md)，新分支 `codex/initials-word-priority`。
修复开启全部模糊音/纠错后 `ssdd` 首页被“舍得、杀得”等较少字候选占据的问题。
共享不可变首字母索引优先完整的一字一个声母匹配，`ssdd` 首选“世世代代”，
`zgrm` 首选“中国人民”，`zhrm` 首选四字的“走火入魔”。有完整同字数词条时仅显示对应词语和
最多两项对应字数的准确历史；没有才走既有较少字、纠错、组句回退。全拼和前缀选择保持原行为。
完整索引避免旧有界首拼搜索提前裁掉低频词，完整同音词分页；正常缩写不标为错拼。

**73 项 Rust**、fmt、Clippy -D warnings、MSVC /W4 /WX C ABI、**7/7 原生 CTest（25.91 s）**通过。
新增 6 项回归覆盖 11 单独模糊音规则、四类独立纠错及合并规则、137 同音词分页、历史上限/短词过滤、
缓存、编辑、词库替换、分隔符、长规范拼音安全及 2/3/4/5/40 字输入；初始化后路径仍零按键分配。
会话 inline+预留 **64,902 bytes** <64 KiB，共享词库堆估算 **13,209,127 bytes**；单次加载 86.957 ms。
100 轮、87540 条真实词库、全规则六个声母缩写的全部逐键/可见标记 P50/P95/P99 为
**1.3/217.8/2260.9 µs**；只计完整匹配的最后一键为 **0.9/1.2/2.3 µs**，不可代替整串或 UI 延迟。
Win11 build 26200、Ryzen 9 9950X 16C/32T、Rust 1.99 MSVC release，详见 [性能口径](PERFORMANCE.md)。

原生生产词库的横/纵候选窗口及 ABI 选词上屏检查通过，截图 build/ui-preview17/。
交付：build/packages/chengyin-windows-x64-0.1.0-preview17-msvc.exe，**4353979 bytes**；
SHA-256 **71b82e45dcf68750d8a095a4ce64407646a055a04ffe7082ef58259e5a610173**。
7-Zip、完整负载/COM、最终三二进制逐字节一致与 21 项许可 ZIP CRC 通过。
证据：build/tests-preview17.txt、initials-test-preview17.txt、clippy-preview17.txt、abi-test-preview17.txt、
native-test-preview17.txt、bench-preview17.txt、ui-test-preview17.txt、package-preview17.txt、delivery-preview17.json。
未修改个人安装、设置、学习；未运行新远程 CI、公开 Release 或安装生命周期。
下一步：安装 preview17 后复验真实宿主的首拼输入及前缀上屏，物理混合 DPI 和安装生命周期继续独立验收。

## 已结项阶段：preview8–16

**2026-10-05：Windows preview8–16 开发阶段已结束。** 整理、分支合入及交付清单见
[阶段结项记录](WINDOWS_PHASE_WRAPUP.md)。后续需求另起开发分支，未验收范围保留在记录中。

本阶段最终批次：**preview16 增加从前到后的词组/单字选择，立即上屏所选部分，再匹配剩余拼音。**
任务见 [WINDOWS_PREVIEW16_TASKLIST](WINDOWS_PREVIEW16_TASKLIST.md)。整词、整句和准确/模糊历史字词两线保持优先。
前缀来自准确词库边，按消耗长度优先并支持同音分页；不依赖组句猜测，不受单项未知整句兜底额度约束。
`zhengzebiaodashi` 首选“正则表达式”，随后“正则”、“正”等前缀；选“正则”即上屏这两个字，
剩余 `biaodashi` 重新给出“表达式”、“表达”、“表”等选项，也可连选“正”→“则”→“表达式”。
单个完整音节不做不必要的内部截断；未知尾部仍可修改、取消或通过空格提交其原始拼音。

Windows 默认启用新模式；C ABI v1 追加显式 configure_incremental，旧适配器默认暂存段协议保持不变。
TSF 同一写锁提交选择及剩余预编辑，再收缩 composition 起点，已选文字退出临时编辑。
Home、退格和 Escape 仅影响剩余 raw；数字、鼠标和宿主 Finalize 同一路径，重复异步选择仍合并。
学习只记录被接受的前缀拼音与文字，末尾分隔符不进入学习键，未接受的范围变更不训练。
故障注入发现短输出后的旧光标超界，已在 ShiftStart/GetRange 失败时恢复有效光标、结束编辑并吞掉选择。
鼠标持续编辑检查还补全了模拟宿主写后 EditRecord，使立即及异步选择后的剩余 composition 都受到真实式通知核对。

**67 项 Rust 测试**、fmt、Clippy -D warnings、MSVC /W4 /WX C ABI、
**7/7 原生 Windows CTest（18.44 s）**通过。新增真实词库及 137 同音前缀分页、分隔符、连选、取消、
模式忙拒绝、C ABI 双输出/旧模式兼容、三种宿主选择与 SetText/ShiftStart 故障回归。
8192 历史的初始化后按键路径零分配测试启用立即分段，会话 inline + 预分配容量 **64,894 bytes** <64 KiB。
候选横/纵截图显示整词加前缀，选中后的剩余窗口已人工核对；八页原生设置、字体、模拟多 DPI 回归通过。

性能：Win11 build 26200，Ryzen 9 9950X 16C/32T，Rust 1.99 MSVC release，87540 条词库，100 轮；
以下 real Session 均启用立即分段，计核心 process 与可见字母标记，排除宿主/UI/磁盘：

| 语料/范围 | 样本 | P50 | P95 | P99 |
| --- | --- | --- | --- | --- |
| 全规则六输入，逐键及可见标记 | 4900 | 1.001 ms | 10.713 ms | 13.004 ms |
| 全规则 yingshe/yinshe/yignshe，逐键及标记 | 2000 | 0.261 ms | 3.291 ms | 3.395 ms |
| 无规则五输入，含 60 bytes 长句，逐键 | 12100 | 0.066 ms | 2.683 ms | 3.512 ms |

词库加载 **55.508 ms**，共享词库堆估算 **12,637,655 bytes**。零按键分配不包含成功学习确认的快照分配。
合成 8192 历史与缓存、确认和查询基准另列 build/bench-preview16.txt，不能替代独立输入质量或端到端延迟测量。

交付：build/packages/chengyin-windows-x64-0.1.0-preview16-msvc.exe，**4385302 bytes**；
SHA-256 **c0d0bc1e9203033e5506194adca18632813afa77560dfac1cd1eee66e437c299**。
包预检查、7-Zip、解包全负载哈希/COM、三二进制与最终构建一致及 21 项许可 ZIP CRC 通过。
证据：build/tests-preview16.txt、clippy-preview16.txt、abi-test-preview16.txt、native-test-preview16.txt、
bench-preview16.txt、ui-test-preview16.txt、package-preview16.txt、delivery-preview16.json；截图 build/ui-preview16/。
本批没有替换个人安装或修改个人设置/学习；无新安装生命周期、远程 CI 或公开 Release。

下一步：安装后验证更多真实宿主的分段上屏与 composition 属性；物理混合 DPI 多屏、隔离安装生命周期及独立
长句/歧义切分质量语料继续单独验收；继续降低长句高百分位成本。
升级后需重开已加载旧 DLL 的应用一次，既有学习和用户词库无需清除。

历次状态记录见 [历史归档](history/STATUS_THROUGH_PREVIEW15.md)，各版任务清单继续保留。
