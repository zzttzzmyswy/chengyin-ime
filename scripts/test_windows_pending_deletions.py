#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
from pathlib import Path
import unittest

from test_windows_installed_host import deletion_paths, queued_count


class PendingDeletionTests(unittest.TestCase):
    def test_server_queue_preserves_pairs_and_requires_a_new_exact_deletion(self):
        path = Path(r"C:\Program Files\ChengyinIME\0.1.0-preview38\chengyin_tsf.dll")
        target = str(path)
        plain = "\\??\\" + target
        server = "*1" + plain
        # The runner's earlier lifecycle already enqueued this reused version.
        before = (server + "\0\0\0").encode("utf-16-le")
        after = ("\0".join([server, "", "*9" + plain, "", server, "!" + plain + ".new",
                            plain + ".other", "", server, "", ""]) + "\0").encode("utf-16-le")
        self.assertEqual(queued_count(deletion_paths(before), path), 1)
        self.assertEqual(queued_count(deletion_paths(after), path), 2)
        self.assertEqual(queued_count(deletion_paths((plain + "\0\0\0").encode("utf-16-le")), path), 1)


if __name__ == "__main__":
    unittest.main()
