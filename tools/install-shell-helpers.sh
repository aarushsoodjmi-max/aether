#!/usr/bin/env bash
# Source this file; it updates .bashrc and loads the helpers in the current shell.
if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
    echo "Run: source ~/Projects/aether/tools/install-shell-helpers.sh" >&2
    exit 2
fi

python3 - <<'PY'
from pathlib import Path
import re, shutil, time
home = Path.home()
paths = [home / ".bashrc", home / ".bash_aliases"]
source_line = '[[ -f "$HOME/Projects/aether/tools/aether-shell-helpers.sh" ]] && source "$HOME/Projects/aether/tools/aether-shell-helpers.sh"  # Aether commands'
originals = {}
updated = {}
for path in paths:
    if path.exists():
        originals[path] = path.read_text(errors="surrogateescape")
        text = originals[path]
        text = re.sub(r"(?m)^\s*alias\s+(?:aqemu|aether-test|aether_test)=.*\n?", "", text)
        text = re.sub(r"(?ms)^aether_test\(\)\s*\{.*?^\}\s*\n?", "", text)
        text = re.sub(r"(?ms)^function\s+aether_test\s*(?:\(\))?\s*\{.*?^\}\s*\n?", "", text)
        updated[path] = text

rc = home / ".bashrc"
if rc not in updated:
    originals[rc] = rc.read_text(errors="surrogateescape") if rc.exists() else ""
    updated[rc] = originals[rc]
if "aether-shell-helpers.sh" not in updated[rc]:
    updated[rc] = updated[rc].rstrip() + "\n\n" + source_line + "\n"

stamp = time.strftime("%Y%m%d-%H%M%S")
for path, text in updated.items():
    if text == originals[path]:
        continue
    if path.exists():
        backup = path.with_name(path.name + ".bak-aether-" + stamp)
        # Avoid overwriting a backup if two installer runs happen in one second.
        suffix = 1
        while backup.exists():
            backup = path.with_name(path.name + ".bak-aether-" + stamp + f"-{suffix}")
            suffix += 1
        shutil.copy2(path, backup)
        print("Backed up:", backup)
    path.write_text(text, errors="surrogateescape")
    print("Updated:", path)
PY

source "$HOME/Projects/aether/tools/aether-shell-helpers.sh"
echo "Aether commands loaded: aqemu | aqemu text | aqemu usb | aether-test"
