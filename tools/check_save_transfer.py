#!/usr/bin/env python3
"""save-transfer-v1 source invariants (issue #19): launcher SAF ZIP
export/import exists, validation/backup live in SaveTransfer,
EN+DE+PT strings present, old Download export kept."""
import pathlib
import sys

root = pathlib.Path(__file__).resolve().parent.parent
launcher = (root / "android/app/src/main/java/com/rottr/android/Launcher.java").read_text()
transfer = (root / "android/app/src/main/java/com/rottr/android/SaveTransfer.java").read_text()
en = (root / "android/app/src/main/res/values/strings.xml").read_text()
de = (root / "android/app/src/main/res/values-de/strings.xml").read_text()
pt = (root / "android/app/src/main/res/values-pt/strings.xml").read_text()

checks = [
    ("save-transfer-v1" in launcher and "save-transfer-v1" in transfer, "marker"),
    ("EXPORT_SAVES" in launcher and "IMPORT_SAVES" in launcher, "request codes"),
    ("ACTION_CREATE_DOCUMENT" in launcher and "rottr-saves-" in launcher, "SAF export"),
    ("confirmSaveImport" in launcher, "import confirmation"),
    ("exportSaveTree" in launcher, "old Download export kept"),
    ("saves-backup-" in transfer, "pre-import backup"),
    ("normalizeEntry" in transfer and '".."' in transfer, "traversal gate"),
    ("MAX_TOTAL_BYTES" in transfer, "size limits"),
    (all("btn_import_saves" in x for x in (en, de, pt)), "EN+DE+PT import string"),
    (all("btn_export_saves_zip" in x for x in (en, de, pt)), "EN+DE+PT export string"),
]
failed = [name for ok, name in checks if not ok]
for ok, name in checks:
    print(("ok " if ok else "FAIL ") + name)
sys.exit(1 if failed else 0)
