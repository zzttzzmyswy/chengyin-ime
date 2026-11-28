#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Observe the committed contents of real GTK/Qt entry widgets on the test display."""
import sys
from pathlib import Path

toolkit, destination = sys.argv[1:]
output = Path(destination)
title = "Chengyin " + toolkit + " editor"


def record(text):
    output.write_text(text, encoding="utf-8")


if toolkit == "GTK3":
    import gi
    gi.require_version("Gtk", "3.0")
    from gi.repository import Gtk
    window = Gtk.Window(title=title)
    entry = Gtk.Entry()
    entry.connect("changed", lambda field: record(field.get_text()))
    window.add(entry)
    window.show_all()
    entry.grab_focus()
    Gtk.main()
elif toolkit == "Qt5":
    from PyQt5.QtWidgets import QApplication, QLineEdit
    app = QApplication([title])
    entry = QLineEdit()
    entry.setWindowTitle(title)
    entry.textChanged.connect(record)
    entry.show()
    entry.setFocus()
    app.exec()
else:
    raise ValueError("Unknown toolkit")
