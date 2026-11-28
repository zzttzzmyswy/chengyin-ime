#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Observe real editor events. All test input comes from the test display."""
from pathlib import Path
import sys

toolkit, directory, backend = sys.argv[1:]
output = Path(directory)
title = f"Chengyin {toolkit} editor"


def observe(kind, value):
    print(f"{toolkit} {kind} {value!r}", flush=True)
    if kind in {"text", "preedit", "focus"}:
        temporary = output / (kind + ".tmp")
        temporary.write_text(value, encoding="utf-8")
        temporary.replace(output / kind)


if toolkit == "GTK3":
    import gi
    gi.require_version("Gtk", "3.0")
    from gi.repository import Gdk, Gtk

    window = Gtk.Window(title=title)
    display_type = window.get_display().__gtype__.name
    observe("backend", display_type)
    if display_type != {"x11": "GdkX11Display", "wayland": "GdkWaylandDisplay"}[backend]:
        raise RuntimeError(f"Unexpected GTK display {display_type}")
    entry = Gtk.Entry()
    entry.connect("changed", lambda field: observe("text", field.get_text()))
    entry.connect("preedit-changed", lambda _field, text: observe("preedit", text))
    entry.connect("focus-in-event", lambda *_: observe("focus", "in"))
    entry.connect("focus-out-event", lambda *_: observe("focus", "out"))
    entry.connect("key-press-event", lambda _field, event: observe("key", Gdk.keyval_name(event.keyval)))
    window.add(entry)
    window.show_all()
    entry.grab_focus()
    observe("text", entry.get_text())
    Gtk.main()
elif toolkit == "Qt5":
    from PyQt5.QtWidgets import QApplication, QLineEdit

    class Editor(QLineEdit):
        def focusInEvent(self, event):
            super().focusInEvent(event)
            observe("focus", "in")

        def focusOutEvent(self, event):
            super().focusOutEvent(event)
            observe("focus", "out")

        def keyPressEvent(self, event):
            observe("key", event.key())
            super().keyPressEvent(event)

        def inputMethodEvent(self, event):
            observe("preedit", event.preeditString())
            if event.commitString():
                observe("commit", event.commitString())
            super().inputMethodEvent(event)

    app = QApplication([title])
    observe("backend", app.platformName())
    if app.platformName() != {"x11": "xcb", "wayland": "wayland"}[backend]:
        raise RuntimeError(f"Unexpected Qt platform {app.platformName()}")
    entry = Editor()
    entry.setWindowTitle(title)
    entry.textChanged.connect(lambda text: observe("text", text))
    entry.show()
    entry.setFocus()
    observe("text", entry.text())
    app.exec()
else:
    raise ValueError(f"Unknown toolkit: {toolkit}")
