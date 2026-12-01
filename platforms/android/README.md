# Android 开发 APK

在 Linux x86_64 上使用 JDK 17、Android SDK Platform 35、Build Tools 35.0.0 和 NDK 28.2.13676358。在本目录执行：

```sh
sdkmanager "platforms;android-35" "build-tools;35.0.0" "ndk;28.2.13676358"
rustup target add aarch64-linux-android x86_64-linux-android
./gradlew assembleDebug testDebugUnitTest
```

将 ANDROID_HOME 指向 SDK。Gradle wrapper 从 version.json 读取 APK 版本，
构建 arm64-v8a 与 x86_64 的 Rust C ABI 库及 JNI 桥，并将完整 r5 和来源许可打入 assets。
开发包在 `build/outputs/apk/debug/`。IME 将未确认的拼音展示在键盘内，点选候选后才写入编辑框。
每次开始编辑均创建独立会话。密码字段直接输入，不进入解码器。此版本没有学习文件或网络权限。

## API 26 隔离验收

创建专用 API 26 x86_64 AVD，名称以 chengyin-test- 开头。以下命令在新终端分别运行，
将端口和名称替换为本次分配的值。每个 adb 操作都限定到显式序列号。

```sh
sdkmanager 'system-images;android-26;google_apis;x86_64'
avdmanager create avd -n chengyin-test-api26 -k 'system-images;android-26;google_apis;x86_64' -d pixel
emulator -avd chengyin-test-api26 -port 5580 -no-snapshot
# 开机后
ANDROID_SERIAL=emulator-5580 CHENGYIN_TEST_AVD=chengyin-test-api26 ./gradlew isolatedImeTest
```

验收任务在任何安装前核对 AVD 名称、API 与 ABI。它安装开发包及测试包，启用澄音，
在调试版双编辑框夹具内通过系统无障碍接口点击真实软键。
JNI 用例在释放原始词库句柄后继续使用会话，验证中文候选与提交文本。
测试输出与候选、上屏截图保存在 `build/evidence/`。

## 键盘操作

中文每页最多五个候选。点上一页或下一页翻页，两端不可用的按钮变灰。
空格确认当前候选，有组合时回车键显示「上屏拼音」，点击后在当前编辑框提交原拼音，取消键丢弃组合。组合为空时，
空格直接写入，回车执行宿主声明的动作，或在多行编辑框换行。
切换英文或符号时丢弃尚未确认的拼音，保留正文、选区和光标。
英文键盘的 Shift 使下一个字母大写，再按一次可取消。半角句点可在英文页或符号页输入。
进入另一个普通编辑框时从中文首页重新开始。密码框直接输入，数字框显示数字键盘。

隔离测试还从测试 APK 的独立进程打开编辑器，检查跨进程选区删除、下一项、
完成动作和受限字段。密码场景仅断言光标位置与字符数，不保存字段值或截图。
