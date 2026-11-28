#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Offline checks for dictionary nominations and the separate holdout."""
from pathlib import Path
import tempfile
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
        self.assertEqual(audit.sha(audit.HOLDOUT), "68717853a8a4e2b73f5c87d6e5768e154897e49d9b1c0b792dbf3cb23912d160")
        samples = audit.holdout_rows(audit.HOLDOUT, audit.ROOT / "data/eval/quality.tsv")
        self.assertEqual((len(samples), len({category for category, _, _ in samples})), (25, 5))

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
