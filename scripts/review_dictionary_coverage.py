#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Audit dictionary families, targeted v1–v3 regressions and the independent v4 sample."""
import argparse
import csv
import hashlib
from pathlib import Path
import re
import subprocess
import sys
import unicodedata

ROOT = Path(__file__).resolve().parents[1]
EVAL = ROOT / "data/eval"
CORPORA = (
    (EVAL / "modern_holdout_v1.tsv", "v1 定向回归", "modern-ranks.tsv"),
    (EVAL / "modern_holdout_v2.tsv", "v2 定向回归", "modern-ranks-v2.tsv"),
    (EVAL / "modern_holdout_v3.tsv", "v3 定向回归", "modern-ranks-v3.tsv"),
    (EVAL / "modern_holdout_v4.tsv", "v4 独立留出", "modern-ranks-v4.tsv"),
)


def rows(path):
    with path.open(encoding="utf-8") as source:
        for line in source:
            line = line.rstrip("\r\n")
            if line and not line.startswith("#"):
                yield line.split("\t")


def han(text):
    return all(unicodedata.name(c, "").startswith(("CJK UNIFIED IDEOGRAPH-", "CJK COMPATIBILITY IDEOGRAPH-"))
               for c in text)


def audit_families(dictionary):
    exact = {(spelling, word) for spelling, word, _weight in rows(dictionary)}
    families = {}
    for spelling, word, _weight in rows(dictionary):
        syllables = spelling.split("'")
        if len(word) != len(syllables) or len(word) < 3 or not han(word):
            continue
        for length in (2, 3):
            if length >= len(word):
                continue
            for start in range(len(word) - length + 1):
                end = start + length
                short = word[start:end]
                reading = "'".join(syllables[start:end])
                key = (reading, short)
                if key not in families:
                    families[key] = (set(), set(), set())
                parents, neighbors, split_parents = families[key]
                parents.add(word)
                neighbors.add((word[start-1:start] if start else "", word[end:end+1]))
                # Boundary compounds provide stronger evidence when the
                # remaining two or more syllables form a complete entry.
                if start == 0 and len(word) - end >= 2 and ("'".join(syllables[end:]), word[end:]) in exact:
                    split_parents.add(word)
                if end == len(word) and start >= 2 and ("'".join(syllables[:start]), word[:start]) in exact:
                    split_parents.add(word)

    qualified = []
    for (reading, word), (parents, neighbors, split_parents) in families.items():
        if len(parents) < 3 or len(neighbors) < 2:
            continue
        status = "covered" if (reading, word) in exact else "missing"
        left = len({before for before, _ in neighbors})
        right = len({after for _, after in neighbors})
        examples = sorted(split_parents) + sorted(parents - split_parents)
        qualified.append((status, reading, word, len(parents), len(neighbors), left, right,
                          len(split_parents), "、".join(examples[:4])))
    # A frequent substring of one larger stem may have only one neighbor on
    # one side. Show stems with independent evidence on both sides first.
    qualified.sort(key=lambda r: (r[0] != "missing", -r[7], -min(r[5], r[6]), -r[3], -r[4], r[1], r[2]))
    return qualified, {(spelling.replace("'", ""), word) for spelling, word in exact}


def holdout_rows(path, *prior_corpora):
    old_inputs, old_words = set(), set()
    for corpus in prior_corpora:
        for row in rows(corpus):
            old_inputs.add(row[3].replace("'", ""))
            old_words.add(row[4])
    samples = list(rows(path))
    if not samples:
        raise ValueError("Empty diagnostic holdout")
    for category, split, flags, typed, word, train, bucket, _note in samples:
        if (not category or split != "test" or flags != "0" or train or not bucket or
                not re.fullmatch(r"[a-z]+", typed) or not word or not han(word)):
            raise ValueError(f"Invalid diagnostic sample {typed!r}")
        if typed in old_inputs or word in old_words:
            raise ValueError(f"Overlapping diagnostic sample {typed} / {word}")
        old_inputs.add(typed)
        old_words.add(word)
    return [(r[0], r[3], r[4]) for r in samples]


def ranks(reporter, binary, corpus, samples, incremental):
    command = [str(reporter.resolve()), str(corpus), "--ranks", "--dict", str(binary)]
    if incremental:
        command.append("--incremental")
    output = subprocess.check_output(command, encoding="utf-8")
    result = {}
    for line in output.splitlines():
        if line.startswith("rank\t"):
            _, typed, word, rank, first = line.split("\t")
            if (typed, word) in result:
                raise ValueError(f"Duplicate result for {typed}")
            result[typed, word] = (int(rank), first)
    if set(result) != {(typed, word) for _, typed, word in samples}:
        raise ValueError("Quality reporter did not evaluate exactly the supplied holdout")
    return result


def sha(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def coverage_counts(rows, keys=None):
    positions = [rows[key][0] for key in (rows if keys is None else keys)]
    return positions.count(1), sum(0 < rank <= 9 for rank in positions), sum(rank > 0 for rank in positions)


def write_tsv(path, header, values):
    with path.open("w", encoding="utf-8", newline="") as out:
        writer = csv.writer(out, delimiter="\t", lineterminator="\n")
        writer.writerow(header)
        writer.writerows(values)


def report_sample(args, corpus, samples, label, filename, exact, report, changes):
    denominator = len(samples)
    report.extend(["", f"## {label}", "",
                   f"{denominator} 条；样本 SHA-256 `{sha(corpus)}`。", "",
                   "|模式|目标长度|首选|前九|翻页后命中|未检出|", "|---|---|---:|---:|---:|---:|"])
    detailed, declines, modes = [], [], {}
    keys = [(typed, target) for _, typed, target in samples]
    lengths = (("全部", keys), ("两字", [key for key in keys if len(key[1]) == 2]),
               ("三字及以上", [key for key in keys if len(key[1]) >= 3]))
    for name, incremental in (("暂存", False), ("增量", True)):
        current = ranks(args.reporter, args.binary, corpus, samples, incremental)
        modes[name] = current
        baseline = None
        if args.baseline_binary:
            baseline = ranks(args.baseline_reporter or args.reporter, args.baseline_binary, corpus, samples, incremental)
        for group, positions in lengths:
            n = len(positions)
            if not n:
                continue
            top1, top9, reached = coverage_counts(current, positions)
            cells = [f"{value}/{n}" for value in (top1, top9, reached - top9, n - reached)]
            if baseline is not None:
                old1, old9, old_reached = coverage_counts(baseline, positions)
                old_counts = (old1, old9, old_reached - old9, n - old_reached)
                cells = [f"{old}/{n} → {new}" for old, new in zip(old_counts, cells)]
                if group == "全部" and (top1 < old1 or top9 < old9 or reached < old_reached):
                    declines.append(f"{label} · {name}")
            report.append(f"|{name}|{group}|" + "|".join(cells) + "|")
        for category, typed, target in samples:
            rank, first = current[typed, target]
            detailed.append((name, category, typed, target, (typed, target) in exact, rank or "", first))
            if baseline is not None:
                old_rank, old_first = baseline[typed, target]
                if (old_rank, old_first) != (rank, first):
                    changes.append((label, name, category, typed, target, old_rank or "", rank or "", old_first, first))
    report.extend(["", "至少一种模式未排首选的目标如下。完整名次和实际首选见 `" + filename + "`。", "",
                   "|目标|拼音|独立词条|暂存名次|增量名次|", "|---|---|---|---:|---:|"])
    for _, typed, target in samples:
        normal = modes["暂存"][typed, target][0]
        incremental = modes["增量"][typed, target][0]
        if (normal, incremental) != (1, 1):
            report.append(f"|{target}|{typed}|{'有' if (typed, target) in exact else '无'}|"
                          f"{normal or '—'}|{incremental or '—'}|")
    write_tsv(args.output / filename, ["mode", "category", "input", "target", "lexical_entry", "rank", "first_candidate"], detailed)
    return declines


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dictionary", type=Path, default=ROOT / "data/daily.tsv")
    parser.add_argument("--binary", type=Path, default=ROOT / "data/daily.mswydict")
    parser.add_argument("--baseline-binary", type=Path, help="compare ranks and stop on a top-1/top-9/reach loss in any sample and mode")
    parser.add_argument("--baseline-reporter", type=Path, help="baseline decoder executable; defaults to the candidate reporter")
    executable = "quality_report.exe" if sys.platform == "win32" else "quality_report"
    parser.add_argument("--reporter", type=Path, default=ROOT / "target/release/examples" / executable)
    parser.add_argument("--output", type=Path, required=True, help="directory for review reports")
    args = parser.parse_args()
    if args.baseline_reporter and not args.baseline_binary:
        parser.error("--baseline-reporter requires --baseline-binary")
    families, exact = audit_families(args.dictionary)
    args.output.mkdir(parents=True, exist_ok=True)
    write_tsv(args.output / "shortword-families.tsv",
              ["status", "reading", "word", "parent_count", "neighbor_contexts",
               "left_contexts", "right_contexts", "attested_remainders", "examples"], families)
    missing = [r for r in families if r[0] == "missing"]
    report = [
        "# 词库覆盖审查", "",
        f"TSV SHA-256 `{sha(args.dictionary)}`。二进制 SHA-256 `{sha(args.binary)}`。",
        "",
        "## 长词族中的短词", "",
        f"{len(families)} 组达到提名条件，其中 {len(missing)} 组缺少相同读音的独立词条。"
        "下表按移除短词后仍能独立成词的长词数列出前 15 个候选，余部至少两字。同分时优先两侧邻字均有变化的候选。"
        "切出片段后仍需人工确认能否独立成词。", "",
        "|短词|读音|长词数|余部成词数|例词|", "|---|---|---:|---:|---|",
    ]
    report.extend(f"|{word}|{reading}|{count}|{splits}|{examples}|"
                  for _, reading, word, count, _, _, _, splits, examples in missing[:15])
    report.extend(["", "## 测量条件", "",
                   "每条使用新会话、连续全拼、空白学习档案与关闭的模糊音及错键设置。每页 9 项，最多翻页 200 次。"
                   "名次按完整候选文字匹配，场景提示不传给解码器。两种模式分别计数。",
                   "v1 至 v3 用于定向回归。v4 独立冻结，八个场景各有两条两字词和四条较长输入。"
                   "四个样本在暂存、增量模式下分别比较首选、前九、可达数。长度分层帮助检查短词和长输入的表现。"
                   "各场景等额自拟，结果不能估算实际用户输入的整体命中率。"
                   "若后续依据 v4 调整词典或解码器，需另行冻结样本评估泛化。"])
    if args.baseline_binary:
        report.append(f"箭头表示基线 → 候选；基线二进制 SHA-256 `{sha(args.baseline_binary)}`。")
        report.append(f"基线评测程序 SHA-256 `{sha(args.baseline_reporter or args.reporter)}`；"
                      f"候选评测程序 SHA-256 `{sha(args.reporter)}`。")
    changes, declines, denominators = [], [], []
    prior_corpora = [EVAL / "quality.tsv"]
    for corpus, label, filename in CORPORA:
        samples = holdout_rows(corpus, *prior_corpora)
        denominators.append(f"{label.split()[0]}={len(samples)}")
        declines.extend(report_sample(args, corpus, samples, label, filename, exact, report, changes))
        prior_corpora.append(corpus)
    write_tsv(args.output / "modern-rank-changes.tsv",
              ["sample", "mode", "category", "input", "target", "baseline_rank", "candidate_rank",
               "baseline_first", "candidate_first"], changes)
    if args.baseline_binary:
        report.extend(["", "## 逐项差异", "",
                       f"共有 {len(changes)} 个样本与模式组合的目标名次或首选文字改变。详见 `modern-rank-changes.tsv`。"])
    (args.output / "coverage.md").write_text("\n".join(report) + "\n", encoding="utf-8", newline="\n")
    print(f"{len(missing)} family nominations; {', '.join(denominators)} inputs per mode: {args.output}")
    if declines:
        raise SystemExit("Review required: top-1/top-9/reach declined in " + ", ".join(declines))


if __name__ == "__main__":
    main()
