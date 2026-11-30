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

## 文件与中断恢复

`FileStore` 使用 `<profile>.sync.pending` 作为事务记录。v2 包含来源身份、上传摘要、待办标志、提交前档案摘要及完整的新 Profile 与同步元数据。整份记录带长度和 CRC，提交点为同目录临时文件的持久替换。其余两个文件是供宿主读取的档案及元数据副本。

| 中断位置 | 下次打开 |
| --- | --- |
| 替换事务记录之前 | 读到前一次完整提交 |
| 替换事务记录之后、更新任一副本之前或期间 | 从同一记录补写副本，恢复已提交的清除、上传摘要和档案 |
| 三份文件均已发布 | 直接读取该次状态 |

宿主应在启动时先调用 `load()`，正常学习保存与同步共用同一个事务入口。宿主从 `load()` 返回的状态修改 Profile 并置 `needsUpload` 后调用 `commit()`，新建档案同时给出安装身份。`commit()` 在本地文件锁内核对档案和事务版本，冲突时调用方从最新状态重做本次修改。原有独立 Profile 和 v1 队列可以读取，下一次提交升级格式。校验失败会报告存储错误并保留现场。

## 复验

```sh
bash tests/webdav_sync_e2e.sh
CARGO_PROFILE_TEST_OPT_LEVEL=3 bash scripts/check.sh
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

Windows CI 在临时 runner 上使用 `tests/webdav_winhttp_tls.py` 验证未知 CA、受信任 CA 及主机名错误。它只导入当次生成的测试根证书，并按指纹移除。此阶段的验证范围为共享模块和隔离服务。
