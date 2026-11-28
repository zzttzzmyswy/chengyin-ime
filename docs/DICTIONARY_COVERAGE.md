# 官方词库覆盖审查

每周一 04:23 UTC，`Official dictionary sources` 工作流使用当前版本生成 `dictionary-coverage`。维护者可以在运行摘要中查看短词提名和目标词排名，或下载完整 TSV。这个任务拥有仓库读取权限，即使上游本周没有更新，仍会生成报告。如果上游发生变化，`dictionary-review` 中还会附带候选库的同一份审查与同一解码器的耗时对照。

## 本地复现

从仓库根目录运行以下命令，需要 Python 3.11 或以上和仓库使用的 Rust 工具链。

```sh
cargo build --release --locked -p chengyin-core --example quality_report
python scripts/test_dictionary_coverage.py
python scripts/review_dictionary_coverage.py --output build/dictionary-coverage/r2
```

传入同一修订的可读词表和编译词库即可重放旧版本。以下命令适用于 Bash，Git 直接将二进制对象写入文件。

```sh
mkdir -p build/dictionary-coverage/preview37-inputs
git show v0.1.0-preview37:data/daily.tsv > build/dictionary-coverage/preview37-inputs/daily.tsv
git show v0.1.0-preview37:data/daily.mswydict > build/dictionary-coverage/preview37-inputs/daily.mswydict
python scripts/review_dictionary_coverage.py \
  --dictionary build/dictionary-coverage/preview37-inputs/daily.tsv \
  --binary build/dictionary-coverage/preview37-inputs/daily.mswydict \
  --output build/dictionary-coverage/preview37
```

## 长词族提名

`shortword-families.tsv` 枚举与拼音逐字对齐的纯汉字长词里的连续二字、三字片段，保留至少出现在三个不同长词、具有至少两种相邻字组合的项。词首、词尾也算一种边界。查独立词条时同时核对文字与完整音节边界。相同文字的其他读音独立计数。

先列出缺词组，优先考虑切去词首或词尾的短词后，剩下两字以上仍能按对应读音独立成词的长词数。其次比较两侧邻字的多样性、长词数和邻字组合数。自动报告只写入结果目录。维护者可结合例词、语言习惯和许可判断是否需要补词。例如“路街道”可由“东风路街道”等地名产生，有足够例证也未必适合加入。

在 preview37 的 23 个“微信”长词中，17 个的余部可以独立成词，“微信”排在遗漏候选第 4 位。r2 拥有 `wei'xin → 微信`，同组出现在 `covered` 行。旧版共提名 11,868 组，r2 共 11,869 组，这些数量包含语言片段。发现其他缺口时可通过 GitHub 的“提交词库遗漏或排序问题”表单反馈拼音和公开目标词。

## 独立现代词诊断

v1 按账号支付、通讯协作、出行生活、设备无障碍、软件存储五个场景各自拟五条，采用 MIT 许可。冻结前核对了 580 行旧评测和 r2 的八个维护者补词，拼音及目标文字均未重复。测试锁定样本文件 SHA-256，并对旧评测和样本内部逐项查重。后续如依据报告补词，继续把 v1 作为回归诊断；评价新词的泛化收益时应另行冻结未参与调校的样本。[冻结样本](../data/eval/modern_holdout_v1.tsv)

每个样本从新会话输入全拼，停用模糊音、错键和学习训练。暂存与增量各跑一次，每页九项，最多翻页 200 次。`modern-ranks.tsv` 记录词表收录、目标首次出现的名次、实际首选，名次空白表示范围内未检出。由多个词拼成的结果也可能位居首选。

| 词库 | 模式 | 首选 | 前九 | 翻页后命中 | 未检出 |
| --- | --- | ---: | ---: | ---: | ---: |
| preview37 / r2 | 暂存 | 14/25 | 15/25 | 0/25 | 10/25 |
| preview37 / r2 | 增量 | 14/25 | 15/25 | 0/25 | 10/25 |

两库中“换乘”均排第 2，“换成”居首。未检出的十个目标是免密、收款码、投屏、线上会议、充电桩、电子登机牌、锁屏、读屏、语音转写和高对比度。这个小样本描述所列词在共享核心的表现；日常输入准确率还需要更大、有代表性的独立样本。
