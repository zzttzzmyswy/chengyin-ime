## 改动面

`tests/sync_cross_system.sh` 只在 Ubuntu 上把同一个共享库驱动跑两遍，直接调用 C ABI 和 `FileStore` 写学习、用夹具凭据。本 PR 增加**两端真实宿主**经同一个隔离 WebDAV 服务交换学习的用例，并修掉过程中查出的一个缺陷。

| 文件 | 作用 |
| --- | --- |
| `tests/native_sync_check.sh` | 驱动器：起隔离 HTTPS 服务，依次跑两端各自的阶段，最后逐端磁盘读计数 |
| `tests/native_windows_sync.sh` | Windows 角色：真实 runner 直接跑；Linux 上用一次性 Wine 前缀（含根证书导入、`regsvr32` 注册、静态链接的 `trust_ca`） |
| `tests/native_windows_ci.py` | 真实 Windows runner 上的 Windows 角色（`windows-tsf` 作业） |
| `tests/native_fcitx_sync.cpp` | Fcitx 角色：真实 `chengyin::Engine` 按键路径（拼音 → 数字选词 → `ProfileStore` → 引擎 `pollSync`） |
| `tests/native_windows_sync.cpp` | Windows 角色：真实 `chengyin_tsf.dll` 的 TSF 服务、服务自己的学习写入器、同一个 `sync::Host` |
| `tests/native_sync_common.h` | 两端共用的读盘/解码/凭据/结算工具（一份定义，两端不会各说一套） |
| `tests/helpers/trust_ca.cpp` | 把一次性证书导入当前根存储（Wine 的 `certutil` 加不进） |
| `platforms/common/sync_host.cpp` | **缺陷修复**：账户未配置时 `Host::start()` 直接返回 |
| `platforms/fcitx5/engine.{h,cpp}` | `Engine` 增加可选 `caBundlePath`（生产恒为空 = 系统信任库） |
| `tests/sync_host_unit.cpp` | 固定上述修复的三条断言 |
| `.github/workflows/ci.yml` | `webdav-transport` 加 Fcitx 原生角色；`windows-tsf` 加真实 Windows 角色 |

### 逐阶段（`bash tests/native_sync_check.sh --windows`）

两端先以**空档案相遇**（`docs/PROFILE_SYNC.md` 的首次相遇规则，跳过会退化到迁移边界而不是合并），随后 Fcitx 确认 **2** 次、Windows 确认 **1** 次，各自交换两轮，最后**两端分别从自己的持久档案**解码：

| 阶段 | Fcitx 磁盘 | Windows 磁盘 |
| --- | --- | --- |
| introduce | rows=0 | rows=0 |
| learn | shared=2 | shared=1、other=1 |
| exchange ×2 | — | — |
| verify | **shared=3**、other=1 | **shared=3**、other=1 |

`other` 是「只由对方平台学的行」，用来证明信封真的跨了系统。随后 Fcitx 角色再跑 `offline`（指向无人监听端口：轮次确实未连上、宿主记录断网或保留待办、词仍在盘上）与 `reload`（重启后词仍在、账户沿用）。

### 缺陷修复

`Host::request()` 在学习保存路径上调用 `start()`，而 `start()` 会先取会话锁，于是**从未配置同步的安装第一次上屏就会创建 `<profile>.sync.owner`**，与「未配置时零文件、零锁、零 worker」的承诺不符。现在 `start()` 在账户未配置时直接返回；`testNoFilesUntilConfigured` 增加 `start()`/`request()`/`requestSyncNow()` 三条断言。反向验证：去掉该判断，`sync_host_unit` 出现 2 项失败（`!host.owner()`、`!exists(...sync.owner)`）。

## 验收命令与结果

| 命令 | 结果 |
| --- | --- |
| `CARGO_PROFILE_TEST_OPT_LEVEL=3 bash scripts/check.sh` | **rc=0**（C ABI 187 项 0 失败、宿主层 547 项、transport e2e 281 项；`sync_cross_system.sh` 与 `sync_loopback.sh` 均 PASS） |
| `bash tests/native_sync_check.sh --windows`（本机 Wine 11） | **PASS**：两端各自读盘 **shared=3**，且各带对方独有的行；offline / reload 通过 |
| PR CI（`3ce56be`，[run 46574481903](https://github.com/zzttzzmyswy/chengyin-ime/actions/runs/46574481903)） | **10/10 pass**：`windows-tsf`、`native-cross-system`、`fcitx5`、`fcitx5-sync-credentials`、`webdav-transport`、`arch-package`、`rust`(ubuntu/windows)、`msrv`、`portable-core` |
| `ctest --test-dir <fcitx> -E '^fcitx5-e2e$'` | **13/13** |
| `bash scripts/test_fcitx_sync_credentials.sh` | **109 项**，私有会话总线 + 真实 gnome-keyring |
| `cargo fmt --all -- --check` / `cargo clippy -D warnings` | 通过 |

`native-cross-system` 作业里两端各自的磁盘计数（同一次 CI）：Fcitx `shared=3`、`other=1`；Windows `shared=3`、`other=1`。

## 与设计的偏差

1. `Engine` 构造函数新增可选 `caBundlePath`。共享宿主层早就有同一注入点，而引擎没有暴露它，回环用例无法让 libcurl 信任一次性证书（`CURL_CA_BUNDLE` 对 `CURLOPT_CAINFO` 无效）。生产恒为空。
2. `tests/helpers/trust_ca.cpp` 是新增的小工具：Wine 的 `certutil -addstore` 不写入证书，而 WinHTTP 只认证书存储。
3. 未 bump 版本号：preview43 尚未发布，本 PR 属于该候选。

## 证据边界（重要）

- **Wine 的 `ITfInputProcessorProfileMgr::ActivateProfile` 返回 `E_NOTIMPL`**，按键到不了服务。该环境下驱动会打印这一事实，并改用服务自己的学习写入入口（同一个 `FileStore` 事务、同一把跨进程锁、同一个档案）完成那次确认。**真实按键确认由 `windows-tsf` 作业的 `tests/native_windows_ci.py` 在真实 Windows runner 上执行**（`ActivateProfile` 成功、`MA1` 真的提交「妈」）。本机无法验证该路径，因此不声称已验证。
- 两端未在同一台真实桌面上互连：Windows 侧在 Wine 或一次性 CI runner，Fcitx 侧在 Linux 隔离环境。实机外观与真实续传仍需 MYSWY 确认。

🤖 Generated with [Claude Code](https://claude.com/claude-code)
