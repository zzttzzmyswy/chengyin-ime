# 桌面 WebDAV 传输与断网续传（阶段 2 · MYS-3164）

本页说明 `platforms/common/webdav_sync.h` 提供的桌面后台同步接口：它把 `chengyin-core`
的合并结果搬到 WebDAV 上，并负责凭据、重试、待办队列与原子落盘。**合并语义不在本文**，
见 [学习档案的跨设备合并](PROFILE_SYNC.md)。

代码：`platforms/common/webdav_sync.{h,cpp}`、`webdav_crypto.{h,cpp}`、
`webdav_curl.cpp`（Linux/libcurl）、`webdav_winhttp.cpp`（Windows/WinHTTP）。
测试：`tests/webdav_sync_unit.cpp`（无需网络）、`tests/webdav_sync_e2e.cpp` 与
`tests/webdav_test_server.py`（隔离 HTTPS 端到端）。

## 分层：为什么合并与传输必须分开

| 层 | 位置 | 职责 | 不做的事 |
| --- | --- | --- | --- |
| 核心 | `crates/ime-core/src/sync.rs` | 信封编解码、按设备归因、清除边界、容量与拒绝 | 任何 I/O、线程、套接字、凭据 |
| 共享传输 | `platforms/common/webdav_sync.cpp` | URL、认证、重试、待办队列、原子提交 | 合并语义（一律经 C ABI） |
| 平台后端 | `webdav_curl.cpp` / `webdav_winhttp.cpp` | 一次 HTTPS 请求 | 决定用哪种认证、记录任何内容 |
| 宿主 | Windows TSF / Fcitx 5 | 设置项、系统凭据库、在组合结束后应用结果 | 在按键线程上等待网络 |

`webdav_sync.cpp` 里没有任何一行实现合并：每份信封都走
`chengyin_profile_merge_sync` / `chengyin_profile_clear_sync` /
`chengyin_profile_complete_clear_sync`。语义只有一份实现，Windows 与 Linux 复用同一份。

## 宿主调用顺序

```cpp
SyncConfig config;
config.serverUrl = "https://dav.example/remote.php/dav/files/me";
config.directory = "chengyin/v1";          // 文件落在 <directory>/devices/<device-id>.sync
config.device    = identityFromSyncMetadata();  // 16 字节，随同步元数据持久化
config.caBundlePath = "";                  // 留空用系统信任库；测试可指向私有 CA

auto store = std::make_shared<FileStore>(profilePath);   // 或宿主自己的 LocalStore
SyncService service(config, store);
service.setCredentials(readFromPlatformCredentialStore());
service.start();

// 触发点（三处，都只在宿主线程上调用，立即返回）：
//   1. 学习落盘成功后的节流（例如 ≥5 分钟且有待传变更）
//   2. 设置页「立即同步」
//   3. 空闲定时器
service.request();

// 组合结束后：
Status status;
if (service.poll(status) && status.error == ErrorKind::None) {
    // 重新读取 profile 文件并 set_profile（chengyin_session_set_profile 在组合中返回 BUSY，
    // 调用方据此推迟到下一次）
}
```

**前台不等待网络。** `request()` 只置一个标志并唤醒 worker；`poll()` 只取一次结果。
`stop()` 是唯一会阻塞的调用，并且只在退出时使用。

## 远端布局与并发

```
<serverUrl>/<directory>/devices/<device-id>.sync     # 每台设备只写自己的文件
```

设备 ID 的十六进制小写形式加 `.sync`。客户端用 `PROPFIND Depth:1` 列举该目录，用 `GET`
读取其它设备的文件，用 `PUT` 写自己的文件，用 `MKCOL` 创建 `<directory>` 与
`devices`（`405` 视为已存在）。

**每设备一个文件是对「服务端忽略条件写」的直接应对。** 阶段 1 实测 `rclone serve webdav`
v1.76.0 对 `If-Match` 与 `If-None-Match` 都返回 201 并覆盖，因此客户端不依赖条件请求，
也不依赖 `LOCK`：两台设备写的是两个不同路径，服务端语义再不严格也不会互相覆盖。收敛发生
在**读取别人的信封并合并**这一步，而不是在写入的互斥上。

列举时只接受形如 `<32 位十六进制>.sync` 且解码后是 16 字节的文件名，目录里的其它对象一律
忽略；同一次列举最多取 64 台，与核心的 `MAX_PEERS` 一致。

## 认证

支持 **HTTPS Basic** 与 **HTTPS Digest（RFC 7616，qop=auth，algorithm=MD5）**，也支持
「应用专用密码」——它只是 Basic 的用户名加另一串密码，服务器端语义由用户的服务商决定。

- **共享层决定认证方式。** 后端只负责发出请求，`WWW-Authenticate` 的解析、`Authorization`
  的计算都在 `webdav_sync.cpp` 里，所以两个平台行为一致，一份测试覆盖两端。
  Linux 侧 `CURLOPT_HTTPAUTH` 设为 `CURLAUTH_NONE` 且 `CURLOPT_NETRC` 忽略；
  Windows 侧设置 `WINHTTP_DISABLE_AUTHENTICATION`，不让 WinHTTP 自行应答 401。
- **只接受 HTTPS。** 其它 scheme、带 user info 的 URL、带 query 或 fragment 的 URL 在
  `validate()` 阶段就以 `ErrorKind::Config` 拒绝，不发出任何请求。
- **证书校验不可关闭。** Linux 设置 `CURLOPT_SSL_VERIFYPEER=1`、`CURLOPT_SSL_VERIFYHOST=2`、
  只允许 `https` 协议且不跟随重定向；Windows 设置
  `SECURITY_FLAG_IGNORE_*` 四位并禁止 HTTPS→HTTP 降级重定向。接口里**没有**跳过校验的开关。
- **不可应答的挑战是认证失败。** 例如 `algorithm=SHA-256` 的 Digest：报告 `ErrorKind::Auth`，
  不猜测、不降级为明文，也不把同一份错误凭据反复重发（避免账号被锁）。
- **凭据只活一轮。** `setCredentials()` 存入，`round()` 结束（包括任何提前返回与异常路径）
  立即 `wipe()`——原地写入零再 `clear()`，否则它可能留在于同尺寸的下一次分配里。凭据不进
  `SyncConfig`、不写文件、不进 `Status`、不进日志。

## 待办队列与崩溃恢复

`<profile>.sync.pending` 与档案、同步元数据并列，三者**一起提交**：

```
magic(8)="MSWYQUE0" | version(2) | reserved(2) | crc32(4)
device(16) | flags(1) | reserved(1) | reserved(2) | uploaded_digest(32) | profile_size(4) | profile_prefix(16)
```

`flags` 的位：`0x1` 待上传、`0x2` 有待补齐的清除、`0x4` 带上传回执摘要。
十六字节的档案前缀用来判断「队列描述的档案还是不是磁盘上这一份」。

`FileStore::commit()` 是最小提交单元，顺序是**队列 → 同步元数据 → 档案**，每份都是
临时文件 + `fsync` + `rename`（POSIX 追加目录 `fsync`）。因此崩溃只会留下两种状态：

| 崩溃点 | 磁盘状态 | 恢复方式 |
| --- | --- | --- |
| 档案改名之前 | 旧档案 + 新队列/元数据 | `load` 发现档案与队列记录不符 → 标记待上传，白做一次 `PUT`，绝不丢确认 |
| 全部完成 | 三者一致 | 正常续传 |
| 队列文件损坏 | 档案与元数据完好 | 丢弃队列、保留档案，代价是一次多余上传 |

**提交前的一致性检查。** `commit()` 会重读档案并与 `load()` 时交给宿主的字节比较：不相等
说明宿主在这轮同步期间又落盘了新的学习，此时**放弃本轮结果**并返回 `false`。这是「上传中
新增确认」的保证方式——宿主的保存永远赢，合并本身幂等，下一轮重算即可。

## 一轮同步的顺序

```text
0. 校验配置（无 I/O）
1. MKCOL <directory> / <directory>/devices
2. PROPFIND Depth:1       → 设备列表
3. GET 每个设备（含自己）
4. 若有待补齐的清除：complete_clear(每个读到的信封)
5. merge_sync(每个读到的信封)
6. 导出本机信封；与第 3 步读到的自己那份逐字节相同则跳过 PUT，否则 PUT
7. 一次提交：档案 + 同步元数据 + 待办队列
```

**第 4 步必须先于第 6 步**：清除的补齐只能用「清除发生时远端已有的内容」，核心的行代次
判据保证「上传成功但回执丢失」的重试不会吞掉对端在清除**之后**的确认。

**第 3 步读自己那份不是浪费。** 它与第 6 步导出的字节比较，就是「回执丢失」的核对方式：
上一次 `PUT` 落了地但答案没回来，这一次读回来发现内容已经一致，于是不再写第二遍。

**第 2–3 步的错误分类决定是否继续。** `Auth` 与 `Config` 直接终止整轮——继续下去会用一份
不完整的视图去合并，然后把它上传覆盖；`Transient` 与 `InvalidSnapshot` 只跳过**这一个**
对端并计入 `peersRejected`，整轮仍然有意义——一个损坏的文件不该阻止本机与其它设备同步。

## 错误分类与重试

| `ErrorKind` | 触发 | 宿主该做什么 |
| --- | --- | --- |
| `None` | 本轮完成 | 应用合并结果 |
| `Config` | 非 HTTPS、URL 带凭据、目录非法、设备身份退化、服务器 400/404/405/413 等确定性拒绝 | 打开设置页让用户改 |
| `Auth` | 401/403，或无法应答的挑战 | 提示重新输入凭据；**可以**用新凭据继续 |
| `Transient` | 超时、连接失败、408/429/5xx、响应超限 | 有界退避后重试，队列保留 |
| `InvalidSnapshot` | 单个对端文件损坏/截断/版本未知/超限 | 只跳过该对端；不改变任何本地文件 || `Storage` | 本地读写失败、本轮期间宿主又落盘 | 下一轮重算，队列保留 |
| `Disabled` / `Busy` | 同步关闭 / 已有轮次在跑 | 不做任何事 |

**重试预算**：`attempts`（默认 4）次以内，从 `backoffMs`（默认 200 ms）起翻倍、封顶 2 s，
且总时长不超过 `windowMs`（默认 30 s）。超时不是「整体传输时长上限」——`timeoutMs` 是**无
进展**超时（Linux `LOW_SPEED_*`，Windows `WinHttpSetTimeouts`），所以慢速链路上的大快照仍
然能传完。

**超限不重试。** 后端在读到上限即中止，并把这次中止标成 `overLimit` 而不是传输失败：
同一份过大的文件再下载一次也不会变小，因此它一次就报 `InvalidSnapshot`，不花重试预算、也不被
误判成「你离线了」。

**认证往返不花重试预算。** 每个受保护的集合的第一次请求都会被挑战，这是正常流程而不是失败；
把它算进 `attempts` 会让「既挑战又抖一下」的服务器在第二次就能成功的轮次上失败。

## 清除

MYSWY 已确认的范围：开启同步时**一次清除同时清本机和该同步档案中已同步的记录**；关闭同步时
只清本机。

| 情形 | 调用 | 结果 |
| --- | --- | --- |
| 同步关闭 | `clearThisDeviceOnly()` | 只清本机，不发任何请求，对端与远端**此刻**不变；清除边界仍记在本机，日后重新开启同步时随信封传播，不会让对端的旧副本复活 |
| 同步开启且在网 | `clearLocalLearning()` | 同时读远端已发布内容并命名，`remoteCovered == true` |
| 同步开启但断网 | `clearLocalLearning()` | 本机立即生效，`clearPending` 落盘，重连后由下一轮第 4 步补齐 |

`clearLocalLearning()` 只返回结果，**不写档案**：档案由宿主自己的 writer 发布（Windows
`LearningWriter`、Fcitx `ProfileStore`），这样一次用户操作在宿主侧仍然是一次落盘。它写的是
队列与同步元数据，并把 `clearPending` 置位，所以进程重启后这次清除仍会被补齐。

清除后重新学习的词、以及对端尚未上传的独立确认都能活下来——这是核心按**来源设备的 lifetime
与 covered 差额**记账的结果，传输层只负责在正确时机调用 `complete_clear`。

## 上传回执

核心明确不回答「我这次上传成功了吗」（见 PROFILE_SYNC 的同名小节）。传输层用**自己的**回执：
信封对同一份档案与元数据是确定性字节，所以记下上传那份字节的 SHA-256（存在队列文件里）就是
回执；下一轮再读回自己的文件比较摘要，一致即视为已上传。`GET` 回来的内容超过
`maxSnapshotBytes` 时，后端在**读到上限就中止**而不是读满再接再判断，避免超限文件变成内存问题。

## 凭据与日志不泄漏的保证方式

- `Status::summary` 只由 `errorName()`、计数和固定文本拼成；没有任何代码把 URL、路径、拼写、
  候选文字或凭据拼进去。测试 11 断言服务器的请求日志里既没有测试密码，也没有本轮教过的任何一个词。
- 后端错误串只用 `curl_easy_strerror()` 或固定文本，不追加 URL。
- 测试服务器自己也不记录请求体与查询串，只记录方法与路径（`tests/webdav_test_server.py`）。
- 凭据字符串使用后原地清零。

## 复现

```sh
# 无需网络的部分：哈希向量、URL/目录校验、本地存储崩溃恢复
c++ -std=c++17 -Wall -Wextra -Werror -Iinclude -Iplatforms/common \
    tests/webdav_sync_unit.cpp \
    platforms/common/webdav_sync.cpp platforms/common/webdav_crypto.cpp \
    platforms/common/webdav_curl.cpp \
    -Ltarget/release -lchengyin_ime -lcurl -Wl,-rpath,"$PWD/target/release" \
    -pthread -o target/webdav-sync-test
target/webdav-sync-test

# 完整端到端：隔离 HTTPS WebDAV 服务、真实 TLS、两台设备
bash tests/webdav_sync_e2e.sh
```

`scripts/check.sh` 会在 libcurl 可用时跑这两条；`tests/webdav_sync_e2e.sh` 缺
`python3`/`openssl`/`libcurl` 时以 `77` 跳过。CI 的 `webdav-transport` 作业单独跑它们，
Windows 侧把 `windows_webdav_sync_test` 注册进 CTest，覆盖同一份无网络用例。

实测环境（13.24，Arch Linux，Rust 1.98.0，g++ 16.2.1，libcurl 8.23.0）：
无网络用例 107 项、1.4 s、峰值常驻内存 12.6 MiB；端到端 105 项、37.7 s（含两次构建、
生成证书、启动服务）。同一份无网络用例交叉编译为 `x86_64-pc-windows-gnu` 后在 Wine 下
107 项全部通过，这是「Windows 侧能编译并执行该模块」的证据，**不是** WinHTTP 已在真实
Windows 上完成认证往返的证据：`webdav_winhttp.cpp` 目前只有编译与链接验证，真实 Windows
上的 Basic/Digest 往返仍需实机确认。

## 端到端覆盖的场景

| # | 场景 | 断言 |
| --- | --- | --- |
| 0 | 配置校验 | 非 HTTPS、带 user info、目录逃逸、退化身份全部拒绝 |
| 1 | 首次空交换后离线 1+2 | 两端都得到 3 |
| 2 | Digest | 同一流程；`stale=true` 重新挑战后仍成功 |
| 3 | 重复重放 | 十轮后档案字节不变，计数仍为 3 |
| 4 | 断网清除 + 重启 | 本机立即空；重启后待办仍在；重连补齐后对端也清空，清除后新学的词保留 |
| 5 | 回执丢失 | 第一轮 `Transient` 且有重试；第二轮不重复写（落地写入数不变） |
| 6 | 上传中新增确认 | 上传被拖住时写入的学习仍在，且下一轮送达 |
| 7 | 401/403 | `Auth`，两份档案字节不变；换正确凭据后继续 |
| 8 | 5xx / 超时 | 一次 503 在预算内自愈；超预算报 `Transient` 且档案不变，队列保留 |
| 9 | 超大快照 | 该对端被跳过，档案不变，整轮仍算成功 |
| 10 | 同步关闭时清除 | 只清本机，对端与远端不变 |
| 11 | 日志与状态 | 不含测试凭据，也不含任何教过的词 |

无网络用例（`tests/webdav_sync_unit.cpp`，107 项）另覆盖：MD5/SHA-256 的公开测试向量与
base64；URL、目录与设备身份的拒绝矩阵；Basic 与 Digest 的挑战应答（含 RFC 7616 示例的字段、
`stale=true` 重新挑战、无法应答的 `algorithm=SHA-256`、错误凭据只答一次）；任意命名空间前缀的
PROPFIND 解析，且只有 `<32 位十六进制>.sync` 才算对端；超限一次即报 `InvalidSnapshot` 不重试；
503 在预算内重试、超预算报 `Transient`；本地存储的提交、冲突、损坏队列与档案变更的恢复。

## 已知边界

- **同步关闭时读到对端内容**：`clearThisDeviceOnly()` 特意不读也不写远端，这是「关闭同步只清
  本机」的直接实现。若用户随后重新开启同步，对端仍持有它自己的记录——这与核心文档里
  「从不读取远端的传输层无法点名它没见过的记录」是同一条边界。
- **服务端不创建中间集合**：只 `MKCOL` 两级（`<directory>` 与 `devices`）。更深的 URL 前缀
  必须由用户事先建好，否则报 `Config`，而不是逐级猜测创建。
- **未接入宿主设置与系统凭据库**：本卡只交付传输与后台模块及其测试；Windows 设置页与
  Credential Manager、Fcitx 5 设置与 Secret Service 在下一张卡。
- **未在真实 WebDAV 服务上验证**：全部证据来自隔离的本地 HTTPS 服务。真实服务商的认证、
  配额、路径前缀差异仍需实测，不得据此声称兼容。
