# 词库与许可

官方词库 r5 包含 184,235 条字词，可离线使用。`demo.tsv` 是本项目手写的
98 条 MIT 示例，仅用于回归；不代表正式预载词库。

| 来源 | 固定修订 | 许可 | 用法 |
| --- | --- | --- | --- |
| [Rime pinyin-simp](https://github.com/rime/rime-pinyin-simp) | [固定修订](sources/rime-pinyin-simp/SOURCE.json) | Apache-2.0 | 基础词条和音节表 |
| [jieba](https://github.com/fxsjy/jieba) | [固定修订](sources/jieba/SOURCE.json) | MIT | 常用词及频率 |
| [THUOCL](https://github.com/thunlp/THUOCL) | [固定修订](sources/thuocl/SOURCE.json) | MIT | IT、医学、法律等领域词 |
| [phrase-pinyin-data](https://github.com/mozillazg/phrase-pinyin-data) | [固定修订](sources/phrase-pinyin-data/SOURCE.json) | MIT | 带显式读音的词 |
| 澄音现代生活词 | [modern.tsv](modern.tsv) | MIT，授权全文见本页末尾 | 人工核定词形、音节和权重 |
| Chengyin 自写搭配 | 本仓库 `associations.tsv` | MIT | 离线搭配基线，不是训练语料或准确率评测 |

每个来源的原始文件、完整许可、修订和 SHA256 保存在 `sources/`。
Rime 原始词典说明派生于 Android 开源 PinyinIME，保留原始头部和署名。
代码的 GPL-3.0-or-later 许可不替代词库许可；Windows 安装包的 RUNTIME_LICENSES.zip
同时保留四项词库的 LICENSE、README 和 SOURCE.json。

主动排除的两个候选来源：`rime/rime-essay` 为 LGPL-3.0——排除发生在项目仍按 MIT
分发时（当时不兼容）；改用 GPL-3.0-or-later 后 LGPL-3.0 已可并入，本任务不改变
这一既定的词库取舍，是否重新评估由维护者决定。phrase-pinyin-data 的 `large_pinyin.txt`
混入 CC-CEDICT（CC BY-SA）与汉典数据，再分发许可不清，只取该仓库中 README
明示为 MIT 血统的 `pinyin.txt`。

`python3 scripts/import_daily.py` 校验四个来源的原始文件哈希，离线重建
`daily.tsv` 与 `syllables.txt`。Rime 的音节空格改为撇号、零权重改为 1、
重复项采用最大权重。jieba 只取频率至少 30、2–6 字且每字在 Rime 中读音
唯一的新增词；新增频率为 `max(1, jieba频率 // 50)`，原有词频保留。
THUOCL 无自带读音，按 Rime 单字表推导，多音字与不在音节表中的读音一律不收；
phrase-pinyin-data 用其自带读音（去声调）。新增词一律权重 1，不搬 THUOCL 的
DF（那是另一语料的文档频次，与本词库词频不同尺度）。

新增词还须通过三条规则（见脚本内注释与
[docs/QUALITY_BASELINE.md](../docs/QUALITY_BASELINE.md) 的 I05 小节）：

1. **有词频证据**：THUOCL 的 DF ≥ 1 或 jieba 词频 ≥ 1。THUOCL_animal 的
   17,287 行中有 13,734 行 DF 为 0，即该语料从未统计到这些词。
2. **不扰动既有排名**：目标键与首字母键在基线中的最高权重须为 0 或 ≥2。
3. **不制造精确键压过模糊命中**：该词的字母串不能是某个基线键在一条已启用
   模糊音规则下的“键入像”（否则会凭空造出一个 penalty 0 的精确键，压过原本
   靠该规则命中的词）。

构建时会分别打印三条规则跳过的候选数。现代生活词在四项词源合并后按显式读音加入。重复键保留较高权重。
候选对照中发现有害变化时，把新增读音及具体用例列入 [review-hold.tsv](review-hold.tsv)，后续匹配规则改善时可重新评估。

### 现代词的审查

r5 的 12 个词条由维护者独立编写读音，均使用最低权重 1。补入的名物有借书证、节拍器、副歌和游泳帽，可复用的动词及路线词块有还书、沿原路、原路返回、缝上、戴好、松一松、松土和交作业。原词条及权重全部保留。配套的 16 条自写搭配沿用本页 MIT 许可，随 preview39 核心分发。“泳帽”由“泳＋帽”组合，避免相邻键纠错把原可选前段挤出首页。

r2 补录微信、网约车、共享单车、快递柜、云文档、人脸识别、双因素认证、健康码。四个旧词源没有独立的“微信”，THUOCL 的 IT 词表有“微信公众号”“微信支付”等较长词。微信取 288，使完整输入 `weixin` 的默认首选比原首选威信（287）高一级。其余七词取 1。

r3 补录以下 21 词。维护者独立编写词形、分音节读音与编辑权重，按本页 MIT 条款授权。新词统一采用最低权重 1。

| 场景 | 补录词 |
| --- | --- |
| 支付与出行 | 免密、免密支付、收款码、付款码、乘车码、充电桩、充电站、登机牌、电子登机牌 |
| 设备与无障碍 | 投屏、无线投屏、锁屏、锁屏密码、读屏、屏幕阅读器、高对比度 |
| 协作与软件 | 线上会议、会议链接、语音转写、实时字幕、电商 |

审核以 r2 完整输入和逐键前缀的实际候选为准。THUOCL 的 IT 词表已有“锁屏”，jieba 有“高对比度、充电站、登机牌、电商”。词族报告找到 4 个含“电商”的长词。另一个提名“安卓”有 31 个长词作证，但试加后长串出现跨音节误组词，有四个前缀把原本可选的“宜宾”挤出首页。本次保留已有长词，待改进组合边界后复验这个提名。

新旧词同权时，“免密”会因文字顺序排到“绵密”之前。将已有的“绵密”从 1 调到 2 后，`mianmi` 仍首选“绵密”，“免密”列第二。这是 r3 唯一的既有词权重调整。`dianshang` 依次为“点上、殿上、电商”，`huancheng` 保持“换成、换乘”。修改这些权重应提交对应输入和旧候选的对照。

r4 在 r3 的 184,211 条基础上新增 12 项。下表的音节和权重由项目维护者核定，按本页 MIT 条款授权。

| 场景 | 新词 |
| --- | --- |
| 寄取快递 | 取件、上门取件、取件码、寄件人、快递员、运单号、收货地址 |
| 备餐与点单 | 食材、去冰、少糖 |
| 就医 | 取药 |
| 日程短语 | 周末有约 |

“上门取件”是可直接预约的快递服务名。只补“取件”时，现有客户端仍会优先把这一串拆成“上门、区间”。其他长输入可复用独立词，如“修改／填写＋收货地址”“取药＋窗口”“少糖＋去冰”。锁定的 jieba 原表含有“寄件人、取药”。

“周末有约”是显式收录的一条日程短语。旧客户端本来能分别输入“周末”和“有约”，但整串只给出“周末优越”。把“有约”提高到与“优越”同权 779 仍不能改变整串，再提一级又会改变独立输入 `youyue` 的首选。因此保留原有两个词的权重，只给该日程短语权重 1。

新增词通常取最低权重 1。“食材”取 2，使通用的“石材、时才”保留在前，食材排在低权重的“识才”前。“去冰”和器件“曲柄”同权 1，完整 `qubing` 分列第一、第二。将“曲柄”人为提权后，饮品备注的两种语序都会出现错误的“曲柄”。

唯一改动的既有词“复诊”在 THUOCL 医学原表的 DF 为 4,054，jieba 原表词频为 10。原有“佛振”在 Rime 中权重为 100。把“复诊”从 1 调到 101 后，空白档案首选“复诊”，第二项仍能选“佛振”。这三个来源的数值均保留在各自原表中。

### 更新与复验

每周的 [词源检查](../.github/workflows/dictionary-sources.yml) 比对上游默认分支，只取清单内的文件。下载使用完整提交 ID。LICENSE 或 README 变化时，工作流列出具体来源并停下，待核实数据授权。更新草案附词条增删、权重变化和候选差异，经审阅的源文件可以断网重建。仓库的 `.gitattributes` 保留来源文件的原始字节，包括 THUOCL 地名表的 CR 行尾。

```sh
python3 scripts/refresh_dictionary_sources.py --check
python3 scripts/refresh_dictionary_sources.py
python3 scripts/import_daily.py
cargo run --locked --release -p chengyin-cli -- --compile data/daily.tsv data/daily.mswydict
python3 scripts/refresh_dictionary_sources.py --diff path/to/previous.tsv data/daily.tsv
python3 scripts/dictionary_release.py --refresh
```

源码在 Windows 上以旧行尾规则检出过时，可在新的检出中验证原始字节与构建。验证首页基线时给 `CHENGYIN_BASE_DICTIONARY` 设置更新前的二进制词库路径，给 `CHENGYIN_REPORT_DIR` 设置报告输出目录，然后运行：

```sh
cargo test --release --locked -p chengyin-core --test first_page_baseline -- --ignored --exact review_dictionary_update
```

报告中的 `first-page-changes.tsv` 列出每一处不同的可见页面，可逐项核对候选文字、读音、权重和顺序。另一个文件 `first_page.txt` 是建议的新摘要。审阅完成后同步基线，通过两个输入模式的质量测试，再合入数据更新。

```sh
python3 scripts/import_daily.py
cargo run --release -p chengyin-cli -- --compile data/daily.tsv data/daily.mswydict
cargo run --release -p chengyin-cli -- --import 我的词库.scel 我的词库.mswydict
```

当前写出二进制 v2，兼容读取 v1。v2 沿用连续数组、UTF-8 池和 CRC32，
允许规范词条拼音最长 255 字节；实际一次输入仍最多 63 字节，因此较长
词条可用首拼输入。文字最多 256 UTF-8 字节，词库最多 250,000 条/64 MiB。

共享导入器支持本项目二进制、UTF-8/UTF-16LE TSV、搜狗文本导出
（例如 `'ni'hao 你好`）及经典搜狗 SCEL 0x44/0x45 格式。Windows 设置额外
转换 GBK 文本。重复拼音/文字项取最大词频；追加导入保留原词库。
格式边界与验证证据见 [搜狗兼容说明](../docs/SOGOU_COMPATIBILITY.md)。

词库包含低频古字及异体字；整句由词图组合，不要求每句话预先存在。
联想使用本地词库、常用搭配及当前会话偏好，不读取应用周边文本或联网。

### modern.tsv 的 MIT 授权

Copyright (c) 2026 Chengyin IME contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
