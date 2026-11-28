#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Audit dictionary families and a frozen modern-word holdout without modifying inputs."""
import argparse
import csv
import hashlib
from pathlib import Path
import re
import subprocess
import sys
import unicodedata

ROOT = Path(__file__).resolve().parents[1]
HOLDOUT = ROOT / "data/eval/modern_holdout_v1.tsv"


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


def holdout_rows(path, quality):
    blocked = list(rows(quality))
    old_inputs = {r[3].replace("'", "") for r in blocked}
    old_words = {r[4] for r in blocked}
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


def coverage_counts(rows):
    positions = [rank for rank, _ in rows.values()]
    return positions.count(1), sum(0 < rank <= 9 for rank in positions), sum(rank > 0 for rank in positions)


def write_tsv(path, header, values):
    with path.open("w", encoding="utf-8", newline="") as out:
        writer = csv.writer(out, delimiter="\t", lineterminator="\n")
        writer.writerow(header)
        writer.writerows(values)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dictionary", type=Path, default=ROOT / "data/daily.tsv")
    parser.add_argument("--binary", type=Path, default=ROOT / "data/daily.mswydict")
    parser.add_argument("--baseline-binary", type=Path, help="stop a candidate with lower held-out top-1/top-9/reach")
    executable = "quality_report.exe" if sys.platform == "win32" else "quality_report"
    parser.add_argument("--reporter", type=Path, default=ROOT / "target/release/examples" / executable)
    parser.add_argument("--output", type=Path, required=True, help="directory for review reports")
    args = parser.parse_args()
    samples = holdout_rows(HOLDOUT, ROOT / "data/eval/quality.tsv")
    families, exact = audit_families(args.dictionary)
    modes = {name: ranks(args.reporter, args.binary, HOLDOUT, samples, incremental)
             for name, incremental in (("暂存", False), ("增量", True))}
    args.output.mkdir(parents=True, exist_ok=True)
    write_tsv(args.output / "shortword-families.tsv",
              ["status", "reading", "word", "parent_count", "neighbor_contexts",
               "left_contexts", "right_contexts", "attested_remainders", "examples"], families)
    missing = [r for r in families if r[0] == "missing"]
    report = [
        "# 词库覆盖审查", "",
        f"TSV SHA-256 `{sha(args.dictionary)}`。二进制 SHA-256 `{sha(args.binary)}`。",
        f"冻结样本 SHA-256 `{sha(HOLDOUT)}`。", "",
        "## 长词族中的短词", "",
        f"{len(families)} 组达到提名条件，其中 {len(missing)} 组缺少相同读音的独立词条。"
        "下表按移除短词后仍能独立成词的长词数列出前 15 个候选，余部至少两字。同分时优先两侧邻字均有变化的候选。"
        "切出片段后仍需人工确认能否独立成词。", "",
        "|短词|读音|长词数|余部成词数|例词|", "|---|---|---:|---:|---|",
    ]
    report.extend(f"|{word}|{reading}|{count}|{splits}|{examples}|"
                  for _, reading, word, count, _, _, _, splits, examples in missing[:15])
    report.extend(["", "## 独立现代词留出集", "",
                   f"共 {len(samples)} 条自拟样本。每条使用全拼、空白学习档案、关闭模糊音，按每页 9 项重放，"
                   "最多翻页 200 次。名次按可见候选文字匹配。词表收录与可见候选名次分别记录。", "",
                   "|模式|首选|前九|翻页后命中|未检出|", "|---|---:|---:|---:|---:|"])
    detailed = []
    for name, mode in modes.items():
        positions = [rank for rank, _ in mode.values()]
        report.append(f"|{name}|{positions.count(1)}|{sum(0 < r <= 9 for r in positions)}|"
                      f"{sum(r > 9 for r in positions)}|{positions.count(0)}|")
        for category, typed, word in samples:
            rank, first = mode[typed, word]
            detailed.append((name, category, typed, word, (typed, word) in exact, rank or "", first))
    report.extend(["", "下表列出至少一种模式未排首选的样本。横线表示在检查范围内没有找到。", "",
                   "|目标|拼音|独立词条|暂存名次|增量名次|", "|---|---|---|---:|---:|"])
    for _, typed, word in samples:
        normal = modes["暂存"][typed, word][0]
        incremental = modes["增量"][typed, word][0]
        if (normal, incremental) != (1, 1):
            report.append(f"|{word}|{typed}|{'有' if (typed, word) in exact else '无'}|"
                          f"{normal or '—'}|{incremental or '—'}|")
    write_tsv(args.output / "modern-ranks.tsv",
              ["mode", "category", "input", "target", "lexical_entry", "rank", "first_candidate"], detailed)
    (args.output / "coverage.md").write_text("\n".join(report) + "\n", encoding="utf-8", newline="\n")
    print(f"{len(missing)} family nominations, {len(samples)} held-out inputs in both modes: {args.output}")
    if args.baseline_binary:
        for name, mode in modes.items():
            old = ranks(args.reporter, args.baseline_binary, HOLDOUT, samples, name == "增量")
            before, after = coverage_counts(old), coverage_counts(mode)
            print(f"{name} held-out top-1/top-9/reachable: {before} -> {after}")
            if any(candidate < baseline for baseline, candidate in zip(before, after)):
                raise SystemExit(f"Review required: {name} held-out coverage declined")


if __name__ == "__main__":
    main()
