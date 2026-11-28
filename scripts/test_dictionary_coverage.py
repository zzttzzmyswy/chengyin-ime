#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Offline checks for dictionary nominations and the separate holdout."""
from collections import Counter
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import review_dictionary_coverage as audit


class CoverageTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.directory = Path(directory.name)

    def write(self, name, lines):
        path = self.directory / name
        path.write_text("\n".join(lines) + "\n", encoding="utf-8")
        return path

    def test_short_reading_moves_from_missing_to_covered(self):
        parents = [
            "wei'xin'zhi'fu\t微信支付\t4",
            "qi'ye'wei'xin\t企业微信\t2",
            "gao'wei'xin'qun\t高微信群\t1",
            "wei'xin'zhi'fu\t微信支付\t5",
            "zhi'fu\t支付\t1",
            "wei'xin\t微信活动\t1",  # No one-to-one alignment with characters.
            "we'ixin\t微信\t1",  # Different syllable boundaries.
        ]
        dictionary = self.write("daily.tsv", parents)
        original = dictionary.read_bytes()
        missing, _ = audit.audit_families(dictionary)
        self.assertEqual(dictionary.read_bytes(), original)
        self.assertEqual(missing, [("missing", "wei'xin", "微信", 3, 3, 3, 3, 1, "微信支付、企业微信、高微信群")])
        self.assertEqual(audit.audit_families(self.write("reversed.tsv", reversed(parents)))[0], missing)
        updated = self.write("r2.tsv", parents + ["wei'xin\t微信\t288"])
        covered, exact = audit.audit_families(updated)
        self.assertEqual(covered, [("covered", *missing[0][1:])])
        self.assertIn(("weixin", "微信"), exact)

    def test_repeated_words_or_only_one_neighbor_do_not_qualify(self):
        lines = [
            "niu'rou'mian\t牛肉面\t1", "niu'rou'mian'tang\t牛肉面汤\t2",
            "niu'rou'mian'guan\t牛肉面馆\t3", "xiao'mi'zhou\t小米粥\t1",
            "xiao'mi'zhou\t小米粥\t2", "xiao'mi'zhi\t小米汁\t3",
        ]
        families, _ = audit.audit_families(self.write("words.tsv", lines))
        self.assertFalse({"牛肉", "小米"}.intersection(row[2] for row in families))

    def test_frozen_samples_are_distinct_from_regression_inputs_and_targets(self):
        first, second, third, fourth = [path for path, _, _ in audit.CORPORA]
        self.assertEqual(audit.sha(first), "68717853a8a4e2b73f5c87d6e5768e154897e49d9b1c0b792dbf3cb23912d160")
        self.assertEqual(audit.sha(second), "9de23d0c53fdae0da8180a26ca602168d30e0804ff66fa7e9701c0ac7ede1de3")
        self.assertEqual(audit.sha(third), "f5855f791416d2bf00d7000067dbdaa1cbdea938de7444215839aea05067abd0")
        self.assertEqual(audit.sha(fourth), "87e0d5e390eccae18f1f2b555aeb8283e5b97cd82f8c0b7f60b6d8b2102e9d1e")
        v4 = audit.holdout_rows(fourth, audit.EVAL / "quality.tsv", first, second, third)
        self.assertEqual(Counter((category, len(target) == 2) for category, _, target in v4),
                         {(category, short): count for category in {r[0] for r in v4}
                          for short, count in ((True, 2), (False, 4))})
        self.assertEqual(len(v4), 48)
        v1 = audit.holdout_rows(first, audit.EVAL / "quality.tsv")
        v2 = audit.holdout_rows(second, audit.EVAL / "quality.tsv", first)
        v3 = audit.holdout_rows(third, audit.EVAL / "quality.tsv", first, second)
        self.assertEqual(sorted(Counter(category for category, _, _ in v1).values()), [5] * 5)
        self.assertEqual(sorted(Counter(category for category, _, _ in v2).values()), [5] * 6)
        self.assertEqual(sorted(Counter(category for category, _, _ in v3).values()), [6] * 8)
        self.assertTrue(all(len(target) >= 2 for _, _, target in v3))
        self.assertEqual(sorted(Counter((category, len(target) == 2) for category, _, target in v3).values()), [3] * 16)
        prefix_inputs = {r[0] for r in audit.rows(audit.EVAL / "prefix.tsv")}
        self.assertFalse(prefix_inputs.intersection(typed for _, typed, _ in v2 + v4))

    def test_rank_movements_remain_visible_when_aggregate_counts_cancel(self):
        corpus = self.write("inputs.tsv", ["fixture"])
        args = SimpleNamespace(output=self.directory, reporter="candidate reporter", binary="candidate dictionary",
                               baseline_reporter="baseline reporter", baseline_binary="baseline dictionary")
        samples = [("甲", "ji", "记"), ("乙", "yi", "已"), ("丙", "du", "读")]
        old = {("ji", "记"): (1, "记"), ("yi", "已"): (2, "以"), ("du", "读"): (0, "度")}
        new = {("ji", "记"): (2, "即"), ("yi", "已"): (1, "已"), ("du", "读"): (0, "都")}
        report, changes = [], []
        with patch.object(audit, "ranks", side_effect=[new, old, old, old]) as replay:
            declines = audit.report_sample(args, corpus, samples, "v2", "ranks.tsv", set(), report, changes)
        self.assertEqual([(c.args[0], c.args[1], c.args[-1]) for c in replay.call_args_list],
                         [(args.reporter, args.binary, False), (args.baseline_reporter, args.baseline_binary, False),
                          (args.reporter, args.binary, True), (args.baseline_reporter, args.baseline_binary, True)])
        self.assertFalse(declines)
        self.assertEqual([row[:2] for row in changes], [("v2", "暂存")] * 3)
        self.assertEqual(changes[-1][-4:], ("", "", "度", "都"))
        self.assertIn("1/3 → 1/3", "\n".join(report))
        bad = old.copy()  # demote one target beyond the tested pages
        bad["ji", "记"] = (0, "即")
        with patch.object(audit, "ranks", side_effect=[bad, old, old, old]):
            self.assertEqual(audit.report_sample(args, corpus, samples, "v1", "ranks.tsv", set(), [], []), ["v1 · 暂存"])
        # An incremental-only loss in v3 must not be masked by the unchanged staged mode.
        with patch.object(audit, "ranks", side_effect=[old, old, bad, old]):
            self.assertEqual(audit.report_sample(args, corpus, samples, "v3", "ranks.tsv", set(), [], []), ["v3 · 增量"])

    def test_input_or_target_overlap_and_nonblind_setup_are_rejected(self):
        def row(typed, word, train=""):
            return f"组\ttest\t0\t{typed}\t{word}\t{train}\t组\t自拟"

        baseline = self.write("baseline.tsv", [row("ni'hao", "你好")])
        for samples in ([row("nihao", "拟好")], [row("hao", "你好")],
                        [row("pingan", "平安"), row("pingan", "凭安")],
                        [row("pingan", "平安"), row("ping", "平安")],
                        [row("pingan", "平安", "record:pingan=>平安")]):
            with self.subTest(samples=samples), self.assertRaises(ValueError):
                audit.holdout_rows(self.write("holdout.tsv", samples), baseline)

    def test_each_corpus_and_mode_can_fail_the_final_gate(self):
        self.write("quality.tsv", ["# empty historical fixture"])
        terms = (("shijian", "时间"), ("zhuanhuan", "转换"), ("jinshimen", "金石门"), ("shui", "水"))
        corpora = [(self.write(f"v{i}.tsv", [f"组\ttest\t0\t{key}\t{word}\t\t组\tfixture"]),
                    f"v{i}", f"ranks{i}.tsv") for i, (key, word) in enumerate(terms, start=1)]
        vocabulary = self.write("vocabulary.tsv", ["shi'jian\t时间\t10"])
        base = self.write("base.bin", ["fixture"])
        candidate = self.write("new.bin", ["fixture"])
        argv = ["audit", "--dictionary", str(vocabulary), "--binary", str(candidate),
                "--baseline-binary", str(base), "--reporter", str(vocabulary), "--output", str(self.directory)]
        for corpus, label, _ in corpora:
            for mode, incremental in (("暂存", False), ("增量", True)):
                def replay(_, binary, dataset, samples, inc):
                    _, key, word = samples[0]
                    failed = binary == candidate and dataset == corpus and inc == incremental
                    return {(key, word): (0, "") if failed else (1, word)}
                with self.subTest(label=label, mode=mode), patch.object(audit, "EVAL", self.directory), \
                        patch.object(audit, "CORPORA", corpora), patch.object(audit.sys, "argv", argv), \
                        patch.object(audit, "ranks", side_effect=replay), redirect_stdout(StringIO()):
                    with self.assertRaisesRegex(SystemExit, f"{label} · {mode}$"):
                        audit.main()
                    changed = list(audit.rows(self.directory / "modern-rank-changes.tsv"))
                    self.assertEqual(len(changed), 2)  # header plus the one affected corpus and mode
                    self.assertEqual(changed[1][:2], [label, mode])

    def test_reporter_requires_one_rank_per_sample_including_misses(self):
        inputs = [("交通", "huancheng", "换乘"), ("设备", "duping", "读屏")]
        paths = [self.directory / name for name in ("reporter", "dict", "corpus")]
        hit = "rank\thuancheng\t换乘\t2\t环城\n"
        miss = "rank\tduping\t读屏\t0\t毒品\n"
        with patch.object(audit.subprocess, "check_output", return_value=hit + miss) as run:
            self.assertEqual(audit.ranks(*paths, inputs, True),
                             {("huancheng", "换乘"): (2, "环城"), ("duping", "读屏"): (0, "毒品")})
            self.assertIn("--incremental", run.call_args.args[0])
        for incomplete in (hit, hit + hit + miss):
            with patch.object(audit.subprocess, "check_output", return_value=incomplete), self.assertRaises(ValueError):
                audit.ranks(*paths, inputs, False)


if __name__ == "__main__":
    unittest.main()
