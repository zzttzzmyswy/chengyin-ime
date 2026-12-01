# 桌面 WebDAV 同步

Windows 和 Linux 宿主通过 `platforms/common/webdav_sync.h` 交换学习快照。Rust 核心经 C ABI 完成合并和清除，传输层处理 HTTPS、重试和本地提交。[快照格式与合并规则](PROFILE_SYNC.md)

## 分层

| 层 | 位置 | 职责 |
| --- | --- | --- |
| 合并语义 | `crates/ime-core/src/sync.rs` | 信封格式、按来源贡献记账、清除边界 |
| 传输 | `platforms/common/webdav_sync.*` | HTTPS、认证、重试、按设备写入、单文件事务 |
| 宿主 | `platforms/common/sync_host.*`、`sync_settings.*` | 设置与设备身份、会话内单 worker、账户/目录作用域、两种清除 |
| 字面平台 | `platforms/windows/credential_manager.*`、`platforms/fcitx5/secret_service_store.*` | 系统凭据库 |
| 入口 | `platforms/windows/settings_ui.cpp`（同步页）、`platforms/fcitx5`（配置分组 + `chengyin-sync`） | 开关、地址、账户、凭据、立即同步、清除 |

`sync_host` 与 `sync_settings` 是平台无关的，两端由同一组用例验证（`tests/sync_host_unit.cpp`、
`platforms/windows/test_sync.cpp`、`platforms/fcitx5/test_sync.cpp`），因此 Windows 与 Fcitx 的行为不会各走一套。

## 宿主入口

```cpp
SyncConfig config;
config.serverUrl = "https://dav.example/remote.php/dav/files/me";
config.directory = "chengyin/v1";
config.device = installationId;  // 安装时生成并持久化的 16 字节身份

auto store = std::make_shared<FileStore>(profilePath);
SyncService service(config, store);
service.setCredentialProvider(readFromPlatformCredentialStore);
service.start();                  // 启动后检查待办
// 学习保存后、用户手动同步或空闲定时器触发
service.request();

Status status;
if (service.poll(status) && status.converged) {
    // 组合结束后读取已提交的 Profile，再应用到会话。
}
```

凭据提供器在每轮开始时由后台线程调用。临时凭据只进入 HTTPS 请求。宿主也可通过 `setCredentials` 提供保存在内存中的凭据，再用 `clearCredentials` 清除。设置页、Credential Manager 和 Secret Service 由宿主接入。

`request()` 合并重复请求。已有轮次正在运行时，它可以排入下一轮。临时网络错误或本地版本冲突会触发后台重试。跨轮退避从 200 ms 增长到 30 s，手动请求可以提前唤醒。认证失败等待凭据更新，本地存储失败需检查文件后重试。`stop()` 在卸载线程等待当前操作结束。按键、上屏与候选选择线程只需通知宿主的异步保存队列。

## 设置、设备身份与单 worker

非秘密的半边存在学习档案同目录的 `sync.conf`（`Version=1`、`Account`、`Server`、`Directory`、`Enabled`），
不含任何密码字段；`sync.device` 是 16 字节安装身份，首次创建后只读回、不重铸——重铸会让这台设备已经上传的远端
信封失去归属。两者损坏时整份拒绝并保留原文件，旧设置继续生效。

同一用户会话里只允许一个进程跑 worker：Windows 用 `Local\ChengyinIME.SyncOwner.<摘要>` 命名互斥量，
Linux 用档案旁的 `flock`。其余进程是客户端，仍通过各自已有的通道（Windows `LearningEpoch`、Fcitx
`ProfileStore::reload`）读到合并后的档案，因此多个应用共享一份合并结果，而不会各自轮询服务器、各自折叠同一个对端。

换账户、换服务器或换目录就是换一个远端关系：原作用域的同步元数据与待办一并停放到 `sync.scopes/<摘要>/`，
切回时原样恢复。为此离线清除给账户 A 留下的待办不会被投递给 B。

凭据按**同步档案**（服务根 + 目录 + 账户）存放在系统凭据库（Windows Credential Manager / Secret
Service），而不是按账户名：两个 WebDAV 服务常用同一个登录名，只按账户存放会把 A 服务的密码发给 B。
切换目录或服务即换档案，各自的密码独立保存；切回原档案时原密码仍在，切换不会销毁另一份。密码不进
`sync.conf`、不进日志、不进命令行、不进截图；页面只报告状态（未保存 / 凭据库锁定 / 认证失败 / 离线待传）。

学习保存与后台合并共用同一个事务边界：同步 worker 经 `FileStore` 提交的档案，`ProfileStore` 会通过
`adoptExternal` / `refreshFromDisk` 采纳，因此清除或合并之后的第一次上屏不会被"档案已被外部更改"
拒绝。Windows 用同一份宿主层，因此两端规则一致。

## 网络与回执

配置的 HTTPS 服务根必须存在。客户端从根开始逐段创建配置目录和 `devices`，已存在的集合可重复使用。每个学习来源单独写 `devices/<32位十六进制身份>.sync`。传输仅使用 MKCOL、PROPFIND Depth:1、GET 和 PUT，支持忽略条件写的服务器。

每轮读取列出的信封，包括本机上次上传的内容。客户端先补齐待传播的清除，再合并对端快照，最后上传本机导出结果。读出的本机快照与待传内容摘要相同时可跳过 PUT。确认的 SHA-256、Profile、同步元数据和清除待办在同一事务中发布。如果上传期间有新的本地保存，旧版本的提交会失败，后台重新从最新档案计算。

Basic 和 Digest 都可以使用应用专用密码。Digest 支持 MD5、qop=auth，摘要覆盖 HTTP 方法与发送到源站的请求目标。WinHTTP 使用 Windows 证书信任库，libcurl 使用系统 CA 或指定的 CA 文件。两个后端均验证证书和主机名，并禁用重定向。

| 结果 | 处理 |
| --- | --- |
| `Auth` | 401、403、缺少凭据或无法回答挑战。更新凭据后继续 |
| `Transient` | 连接中断、超时、408、429 或 5xx。在单次请求预算用尽后转入后台退避 |
| `InvalidSnapshot` | 快照损坏、超限或核心拒绝。保留本地状态与待办，等待修复 |
| `Config` | 地址、身份或远端配置错误。纠正配置后重试 |
| `Storage` | 存储读取、校验或持久写入失败。重新打开时先恢复事务 |
| `Busy` | 轮次取消或有并发保存。基于最新提交重新计算 |

状态只含固定说明和计数。网络失败或有一个必需快照未能读取、覆盖或合并时，整轮结束并保留待办。成功完成上传或内容核对并提交到本机后，`converged` 才为真。

## 清除与重学

- **同步开启**时，`clearLocalLearning()` 在本地事务写入空档案、同一次清除的边界及 `clearPending`，随即通知 worker。即使凭据不可用或服务停机，本机也可立即重新学习。后台逐份读取已上传的快照，调用 `chengyin_profile_complete_clear_sync` 补齐边界。对端尚未上传的独立增量和清除后的重学由核心保留。
- **同步关闭**时，只清除本地副本。之后的确认使用新的来源身份，原来源已发布的快照保留。重新启用后，已发布历史可以重新下载，同词的新确认独立累加。新来源从独立时钟开始，继承上一次同步清除的代次和覆盖范围。若那次清除仍待上传，重启后后台继续补齐；若已经完成，对端随后的确认仍保留。安装身份稳定，当前来源身份随事务恢复。已发布的旧来源仍占一个远端设备名额，达到容量上限会报告错误。
- `ClearOutcome::applied` 表示本地已提交。远端完成情况由 `poll()` 的 `completedClear` 返回。
- **未配置同步的安装同样可以清除，且可以重复清除。** 清除提交时使用的就是本安装的持久身份：首次清除会经
  `loadDeviceFile` 创建 `sync.device`，此后无论重启、重复清除，还是随后首次配置账户，都用同一份身份。
  此前每次清除临时铸造一个新身份，第二次清除便被当成"另一个已存在的设备身份"而整份拒绝（报告 `config`
  且本机学习原样保留），首次配置也会与清除写下的身份不一致。`Host::applySettings` 首次配置时复用该身份，
  因此"清除 → 配置 → 再清除"始终落在同一份档案上。
- 真正属于另一台安装的档案仍然拒绝：`openLocal` 对每一处提交入口都无条件比对事务记录的身份与本次身份，
  只有身份一致才采纳，不一致一律报告 `config` 并保持本地文件不变。
- 同步开启时的清除必须同时排入远端义务。`Host::clearLearning` 按当前 `Enabled` 设置构造清除服务；
  若该开关未同步给服务，`clearLocalLearning()` 会退化成仅本机清除，本机词频归零而该同步档案已同步的记录
  仍在——这与产品决定不符，现已由用例固定在 `clearPending` 上。

### 从旧候选升级的档案

`fdf0ac14` 及更早的候选在**从未配置同步**的安装上清除时，每次调用临时铸造一个设备身份并把它连同事务写进
待办，却不写 `sync.device`。新版若在此目录上另行铸造身份，`openLocal` 就会把自己上一轮写下的队列判为
「另一个设备的档案」，首次清除返回 `config`、新词留在盘上，随后首次启用也不上传。

现在 `Host::commitIdentity` 的顺序是：**有身份文件则以它为准**（异设备保护不变）；没有身份文件时，
**采纳事务中已记录的身份**并持久化，而不是另铸一个。只有在既无身份文件、事务里也没有身份（真正的首次提交）
时才新建。`tests/sync_loopback.sh` 的 `legacy` → `upgrade` 两阶段复现了这个目录并验证清除、首次启用与
真实回环上传。

### 轮次记录属于同步档案，而不是安装

`.sync.round` 与元数据、待办一样按**同步档案**（服务根 + 目录 + 账户）归属：`adoptScope` 切换时三者一起
停放与恢复。记录本身也写入 `Scope=`，读取时同时核对档案与安装身份。因此目录 B 或另一个账户**没有运行过**
时读到的是「未运行」，而不是目录 A 的成功结果；切回 A 时 A 自己的轮次随档案一起回来。

### 跨进程的轮次状态

一次同步轮次只发生在持有 worker 的那个进程里：Windows 通常是 TSF 宿主，Fcitx 通常是插件进程。设置页与
`chengyin-sync state` 往往在另一个进程里，读不到 worker 的内存。

因此 worker 每完成一轮，就把它写进档案旁的 `<profile>.sync.round`（`ChengyinSyncRound=1`、本安装身份、
固定词形式的错误类与计数）。该文件只有计数与固定词，没有服务地址、账户、拼写或文本，可以直接展示或附到
问题报告里。`Host::syncState()` 随即把两处证据合成同一个答案：

| 证据 | 来源 |
| --- | --- |
| 最近一轮的错误类、是否收敛、是否上传、对端合并数、变更行数 | `sync.round`，或本进程自己更新的那次轮次 |
| 该记录是否属于当前档案 | `sync.round` 的 `Scope=` 与 `Device=`，对比 `scopeId(settings)` 与事务身份 |
| 是否还欠上传、是否还欠清除 | `<profile>.sync.pending`（`SyncService::summarize`，先经 `adoptScope` 对齐到当前档案） |
| 是否本进程正在跑 | 本进程的 worker |
| 是否断网待传 | 有上传待办，且最近一轮为 `transient`、未收到 HTTP 响应 |

于是任何进程都能区分：**未运行**（无记录且已启用）、**成功**（最近一轮 `ok` 且无待办）、**断网待传**
（待办 + 传输暂时失败且无响应）、**有待补传**（例如凭据缺失或服务返回 HTTP 503）、**尚未配置**。记录中的身份与当前
身份不符（换了档案或换了安装身份）时不采纳，避免把上一份关系的轮次当成这一次的。

## 文件与中断恢复

`FileStore` 使用 `<profile>.sync.pending` 作为事务记录。v2 包含来源身份、上传摘要、待办标志、提交前档案摘要及完整的新 Profile 与同步元数据。整份记录带长度和 CRC，提交点为同目录临时文件的持久替换。其余两个文件是供宿主读取的档案及元数据副本。

**提交顺序**：`commit` 依次写**事务记录 → 同步元数据 → 档案**。

- 记录先写：待办标志（`needsUpload` / `clearPending` / 上传摘要）只存在于事务记录里，记录必须先落地，否则后续任何一次写入失败都会静默丢掉一个已排队的清除。第三批复验实测：清除返回 `applied=1 error=ok clearPending=1`，独立进程重开读到 `clearPending=0`，远端清除从未发出。
- 记录先写之后，`load` **绝不凭内容推测档案**。记录比档案新有两种成因——发布未完成，或用户在提交之后又学习——字节无法区分（同步关闭时的清除提交空档案，而重学同一个词恰好还原出提交前那份档案）。
- 唯一保留的档案恢复**不是推测而是证明**：信封必须满足 `cleared_at <= clock`，而清除标记由记录里的元数据固定。若磁盘档案自身的时钟已低于该标记，它就不可能是本事务描述的那份历史——这正是「记录已写、档案替换未落盘」留下的形态。提交型 `load` 由记录补齐这份档案；只读型 `load`（`Opening::Read`）只报告、不写。学习只会抬高时钟，因此「清除后重学」永远不满足该判据，与前三轮修好的两项不冲突。
- 同步元数据是 Store 独占写入的文件（宿主不会写它，用户操作也不会产生它），因此「记录在、元数据不在」可以无歧义地由提交型 `load` 补齐。

**宿主必须在读取档案之前结清记录**（第四批复验）。上述判据是**严格小于**：它只捕获「档案根本没动过」的形态。若宿主在恢复读取之前先保存了一次学习，旧档案的时钟会被抬到恰好等于清除标记，判据随即失效——而那一刻，被抬高的档案已经把清除掉的行重新写了回去，任何读者都无法再把它与「清除后的正常确认」区分开。第四批复验实测：两端各为 2，清除在待办或元数据替换后中断，Fcitx `ProfileStore::enqueue/flush` 写入一次「吴」，重连后两端及服务端导出均为 3（预期 1）。

Fcitx 写入线程读取待办记录的前 33 字节。若有待办清除、安装身份相符（旧安装可缺少身份文件），且档案时钟低于清除标记，线程从事务记录里的档案开始计数。恢复后的基线与本批新确认通过一次原子替换发布。写入遇到临时错误时，沿用相同的结果重试，同时校验原磁盘档案以防覆盖其他改动。

事务记录格式定义在 `platforms/common/sync_record.h`，`webdav_sync.cpp` 与 `profile_store.cpp` 共用同一份偏移与判据：宿主写入路径刻意不链接传输层（一次按键保存不应依赖 libcurl）。

| 中断位置 | 下次打开 |
| --- | --- |
| 替换记录之前 | 上一次完整提交的状态，标志即上一次的值 |
| 替换记录之后、元数据之前/期间 | 记录即真相：标志（含清除待办）保留；元数据由记录补齐；档案不动；若档案时钟低于记录的清除标记，提交型打开（或宿主的结清）由记录补齐档案并保留待办 |
| 替换元数据之后、档案之前 | 同上（第三批复验的失败点：此前档案保持旧值，清除待办却在下一轮被消耗并上报完成） |
| 全部完成 | 直接读取 |

**这意味着清除的失败是可观测且可重试的**：写记录失败时 `commit` 返回失败，`clearLocalLearning()` 报 `storage`、`applied=0`，磁盘上的学习保持不变；用户重试即成功。报告成功而实际丢失待办（第三批复验的情形）不再可能。

**按版本解析**：v1 记录在 `kPendingBytes`（88 字节）处结束，只含回执字段；来源身份与元数据长度是 v2 载荷字段。读取必须按版本分支，否则每个合法 v1 队列都会越界读 16 字节（第三批复验在 `webdav_sync.cpp:686` 以 AddressSanitizer 定位）。CI 的 `fcitx5` 作业含 ASan CTest，覆盖该路径。

**拒绝必须逐字节无副作用**：`load` 接受 `Opening`，`Identity` 用于提交型调用（身份校验在**任何写入之前**执行），`Read` 用于只读调用。指向另一台安装快照的 `clear` 与 `state` 都只返回拒绝，三份文件一字节不改。`Host::readRecordedIdentity` 用 `Read`。

宿主应在启动时先调用 `load()`，正常学习保存与同步共用同一个事务入口。宿主从 `load()` 返回的状态修改 Profile 并置 `needsUpload` 后调用 `commit()`，新建档案同时给出安装身份。`commit()` 在本地文件锁内核对档案和事务版本，冲突时调用方从最新状态重做本次修改。原有独立 Profile 和 v1 队列可以读取，下一次提交升级格式。校验失败会报告存储错误并保留现场。

## 复验

```sh
bash tests/webdav_sync_e2e.sh
CARGO_PROFILE_TEST_OPT_LEVEL=3 bash scripts/check.sh
# 重复本机清除、首次启用与跨进程轮次状态（回环 HTTPS + 三个独立进程）
bash tests/sync_loopback.sh
# 宿主层（无网络、无凭据库）
c++ -std=c++17 -Wall -Wextra -Werror -Iinclude -Iplatforms/common \
  tests/sync_host_unit.cpp platforms/common/{sync_host,sync_settings,webdav_sync,webdav_crypto,webdav_curl}.cpp \
  -Ltarget/release -lchengyin_ime -lcurl -Wl,-rpath,"$PWD/target/release" -pthread -o target/sync-host-test
target/sync-host-test
# Fcitx 5 接入（真实 Secret Service 需要私有会话总线，见 CI 的 fcitx5-sync-credentials 作业）
ctest --test-dir build/fcitx5 -R 'fcitx5-sync'
# Windows 原生（Credential Manager 往返）
build/windows-msvc/Release/windows_sync_test.exe
```

第一条命令使用回环 HTTPS 服务、临时证书和两个合成档案，覆盖 Basic/Digest、1+2 收敛、重复重放、离线清除、恢复、拒绝认证、超时、5xx、超大快照、上传回执丢失和上传中的学习。第二条还执行无网络的逐提交点恢复与写入失败测试。

`tests/sync_loopback.sh` 用同一个隔离服务把 MYS-3178 的两个复验场景跑成三个独立进程：未配置同步时"学习 →
默认清除 → 再学习 → 再默认清除"逐步读盘（1 → 0 → 1 → 0 → 1），随后首次配置同一服务并完成一次真实轮次，
最后由第三个进程在读不到 worker 内存的情况下报告该轮结果。

Windows CI 在临时 runner 上使用 `tests/webdav_winhttp_tls.py` 验证未知 CA、受信任 CA 及主机名错误。它只导入当次生成的测试根证书，并按指纹移除。此阶段的验证范围为共享模块和隔离服务。

## 原生宿主的跨系统往返（MYS-3179）

上面几条都在共享库层面验证协议。原生宿主的那一半由 `tests/native_sync_check.sh` 覆盖：它启动同一个隔离
HTTPS 服务，然后让两端各自的**真实宿主**参与交换，而不是同一个驱动跑两遍。

| 角色 | 实际经过的入口 | 凭据 | 读盘来源 |
| --- | --- | --- | --- |
| Fcitx 5 | `chengyin::Engine` 的真实按键路径：输入拼音、按数字选词、`ProfileStore` 队列、引擎自己的 `pollSync` 发布 | 私有会话总线上的真实 Secret Service | 该引擎写出的 `profile.bin` |
| Windows | 真实 `chengyin_tsf.dll` 的 TSF 服务：`ActivateProfile` → 一次确认 → 服务自己的学习写入器；同步由同一个 `sync::Host` 完成 | 真实 Credential Manager | 该服务写出的 `learning.profile` |

```bash
# 两端（Linux 上 Windows 角色跑在一次性 Wine 前缀里）
CHENGYIN_WINDOWS_BUILD=build/windows-mingw bash tests/native_sync_check.sh --windows
# 只有 Fcitx 角色
bash tests/native_sync_check.sh
```

每一步都从**各自磁盘上的持久档案**解码该行计数并打印，顺序与共享库脚本一致：两端先以空档案相遇，然后
Fcitx 确认 2 次、Windows 确认 1 次，各自交换两轮，最后两端分别读出 3；Windows 独有的行在 Fcitx 档案里出现，
反之亦然。随后 Fcitx 角色再跑一次断网确认（词仍在盘上、上传仍待补）和一次重启（身份沿用、词仍在）。

**证据边界。**
- Wine 实现了 TSF 的大部分管道，但 `ITfInputProcessorProfileMgr::ActivateProfile` 返回 `E_NOTIMPL`，
  按键到不了服务。此时驱动会打印该事实，并改用服务自己的学习写入入口（同一个 `FileStore` 事务、同一把
  跨进程锁、同一个档案）完成那次确认；真正的按键确认由 `windows-tsf` 作业在真实 Windows runner 上执行
  （`tests/native_windows_ci.py`，`ActivateProfile` 成功、`MA1` 真的提交“妈”）。
- Fcitx 角色所用的回环服务证书通过 `Engine` 构造参数注入（`caBundlePath`，生产恒为空 = 系统信任库）；
  Windows 角色的 WinHTTP 一律用机器证书库，因此脚本把一次性证书导入**一次性 Wine 前缀**的根存储，真实
  runner 上则是导入后按指纹删除。
- 两个宿主没有跑在同一台物理桌面/真机上：Windows 侧运行在 Wine 或一次性 CI runner，Fcitx 侧运行在
  Linux 隔离环境。真实 Windows 桌面与真实 Fcitx 桌面的外观和续传仍待 MYSWY 实机确认。
