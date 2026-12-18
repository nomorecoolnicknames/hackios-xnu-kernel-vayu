#!/usr/bin/env python3
"""Automated verification for task f32/w4 (iOS 16.5 MiRemote.app + replayd + VideoProcessing).

Run from anywhere:

    python3 out/test_f32_i16.py            # quiet, one line per check
    python3 out/test_f32_i16.py -v         # also print each mock run's console output

What it proves
--------------
A. out/com.hakios.jbreg.plist and out/com.apple.replayd.i16.plist are well-formed XML and
   parse with plistlib, and carry exactly the keys they are supposed to carry -- with the two
   launchd-importer keys that produced the <Error> lines on iOS 16.5 absent.
B. The shell command embedded in com.hakios.jbreg.plist passes `sh -n` (and `bash -n` when bash
   is present) unmodified, i.e. as launchd will hand it to /var/jb/bin/sh.
C. A mock filesystem dry run of that same command (only the absolute prefixes are re-rooted)
   proves MiRemote.app is copied into jb-rw/Applications/MiRemote.app with mode 0755 on the
   binary, that /var/mobile/Library/Preferences/com.apple.VideoProcessing.plist ends up with
   threading=auto and max-threads=7, and that every *.app -- MiRemote.app included -- is handed
   to `uicache -p`. Four scenarios: fresh tree, stale copy + seed + plutil, second run, no source.
D. Hygiene: the deliverables carry no credential-shaped strings and no unexpected files.

Exit status is 0 only when every check passes.
"""

import os
import plistlib
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ET
from pathlib import Path

OUT = Path(__file__).resolve().parent
VERBOSE = "-v" in sys.argv or "--verbose" in sys.argv

JBREG = OUT / "com.hakios.jbreg.plist"
REPLAYD = OUT / "com.apple.replayd.i16.plist"
REPLAYD_ENC = OUT / "com.apple.replayd.i16.enc.plist"

JB_APPS = "private/preboot/jb-rw/Applications"
VP = "var/mobile/Library/Preferences/com.apple.VideoProcessing.plist"
HKM = "private/var/tmp/HakiosMetal.clients"

# The two keys launchd's plist importer rejected on iOS 16.5 (in/i16_replay_jbreg_usb.txt:2954-2955).
IMPORTER_REJECTED = ("com.apple.private.security.no-sandbox", "UNUserNotificationCenter")

_results = []


def check(name, condition, detail=""):
    _results.append((name, bool(condition), detail))
    mark = "ok  " if condition else "FAIL"
    line = "%s %s" % (mark, name)
    if detail and not condition:
        line += "\n       %s" % detail
    print(line)
    return bool(condition)


def eq(name, got, want):
    return check(name, got == want, "want %r, got %r" % (want, got))


def load_plist(path):
    with open(path, "rb") as fh:
        return plistlib.load(fh)


# --------------------------------------------------------------------------- A. plist validity

def test_plist_validity():
    for path in (JBREG, REPLAYD, REPLAYD_ENC):
        if not check("A: %s exists" % path.name, path.is_file()):
            continue
        try:
            ET.parse(str(path))
            check("A: %s is well-formed XML" % path.name, True)
        except ET.ParseError as error:
            check("A: %s is well-formed XML" % path.name, False, str(error))
        try:
            data = load_plist(path)
            check("A: %s loads with plistlib" % path.name, isinstance(data, dict))
        except Exception as error:  # noqa: BLE001 - the point is to report any failure
            check("A: %s loads with plistlib" % path.name, False, repr(error))

    jbreg = load_plist(JBREG)
    eq("A: jbreg Label", jbreg.get("Label"), "com.hakios.jbreg")
    eq("A: jbreg ProgramArguments[0:2]", jbreg.get("ProgramArguments", [])[:2], ["/var/jb/bin/sh", "-c"])
    eq("A: jbreg has exactly one embedded command", len(jbreg.get("ProgramArguments", [])), 3)
    eq("A: jbreg RunAtLoad", jbreg.get("RunAtLoad"), True)
    eq("A: jbreg StandardOutPath", jbreg.get("StandardOutPath"), "/dev/console")
    eq("A: jbreg StandardErrorPath", jbreg.get("StandardErrorPath"), "/dev/console")
    eq("A: jbreg keys", sorted(jbreg), ["Label", "ProgramArguments", "RunAtLoad",
                                        "StandardErrorPath", "StandardOutPath"])

    replayd = load_plist(REPLAYD)
    eq("A: replayd Label", replayd.get("Label"), "com.apple.replayd")
    eq("A: replayd ProgramArguments", replayd.get("ProgramArguments"), ["/usr/libexec/replayd"])
    eq("A: replayd UserName", replayd.get("UserName"), "mobile")
    eq("A: replayd GroupName", replayd.get("GroupName"), "mobile")
    eq("A: replayd EnablePressuredExit", replayd.get("EnablePressuredExit"), True)
    eq("A: replayd EnableTransactions", replayd.get("EnableTransactions"), True)
    eq("A: replayd POSIXSpawnType", replayd.get("POSIXSpawnType"), "Adaptive")
    check("A: replayd MachServices is a dict of booleans",
          isinstance(replayd.get("MachServices"), dict)
          and all(value is True for value in replayd["MachServices"].values()),
          repr(replayd.get("MachServices")))
    eq("A: replayd MachServices", replayd.get("MachServices"), {"com.apple.replayd": True})
    eq("A: replayd keys", sorted(replayd), ["EnablePressuredExit", "EnableTransactions",
                                            "GroupName", "Label", "MachServices", "POSIXSpawnType",
                                            "ProgramArguments", "UserName"])
    for key in IMPORTER_REJECTED:
        check("A: replayd does not carry the rejected key %s" % key, key not in replayd)
        check("A: replayd.enc does not carry the rejected key %s" % key,
              key not in load_plist(REPLAYD_ENC))

    enc = load_plist(REPLAYD_ENC)
    eq("A: replayd.enc inserts only libhakios-replay.dylib",
       enc.get("EnvironmentVariables"), {"DYLD_INSERT_LIBRARIES": "/var/jb/usr/lib/libhakios-replay.dylib"})
    eq("A: replayd.enc equals replayd apart from EnvironmentVariables",
       {k: v for k, v in enc.items() if k != "EnvironmentVariables"},
       {k: v for k, v in replayd.items() if k != "EnvironmentVariables"})


# ----------------------------------------------------------------- B. the embedded shell command

def embedded_script():
    return load_plist(JBREG)["ProgramArguments"][2]


def test_shell_syntax(script):
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "jbreg.sh"
        path.write_text(script, encoding="utf-8")
        for shell in ("/bin/sh", "/bin/bash", "/bin/dash"):
            if not os.path.exists(shell):
                continue
            proc = subprocess.run([shell, "-n", str(path)], capture_output=True, text=True)
            check("B: %s -n accepts the embedded command" % shell, proc.returncode == 0,
                  (proc.stdout + proc.stderr).strip())

    check("B: no bash-only [[ in the command", "[[" not in script)
    check("B: MiRemote.app is copied from /redwood first",
          script.index("/redwood/Applications/MiRemote.app") < script.index("/Applications/MiRemote.app"))
    check("B: the copy is staged then renamed",
          ".MiRemote.app.new" in script and re.search(r"mv \"\$stage\" \"\$JB_APPS/MiRemote\.app\"", script))
    check("B: mkdir -p of the applications directory", 'mkdir -p "$JB_APPS"' in script)
    check("B: chmod -R a+rX on the copy", 'chmod -R a+rX "$stage"' in script)
    check("B: chmod 0755 on the MiRemote binary", 'chmod 0755 "$stage/MiRemote"' in script)
    check("B: copy guarded by the JB_APPS test", re.search(r"if mkdir -p \"\$JB_APPS\" 2>/dev/null && \[ -d \"\$JB_APPS\" \]", script))
    check("B: uicache -p in a retry loop", 'for try in 1 2 3 4 5 6 7 8 9 10' in script and '"$UICACHE" -p "$app"' in script)
    check("B: the loop runs over the jb-rw *.app glob", 'for app in "$JB_APPS"/*.app' in script)
    check("B: ls_rebuild fallback for com.hakios.miremote", "--app=com.hakios.miremote" in script)
    check("B: VideoProcessing seeded with threading=auto",
          "<key>threading</key>" in script and "<string>auto</string>" in script)
    check("B: VideoProcessing seeded with max-threads=7",
          "<key>max-threads</key>" in script and "<string>7</string>" in script)
    check("B: VideoProcessing copy from /redwood/etc is non-fatal",
          'cp /redwood/etc/com.apple.VideoProcessing.plist "$VP" 2>/dev/null || true' in script)


# --------------------------------------------------------- C. mock filesystem dry run

ABSPATH_RE = re.compile(
    r'(?<![\w/$-])/(?=(?:var/jb|var/mobile|private/preboot|private/var|redwood|Applications)\b)')

UICACHE_STUB = """#!/bin/sh
echo "uicache $*" >> "$UICACHE_LOG"
app=
for a in "$@"; do app=$a; done
if [ -f "$app/.fail-once" ]; then
	rm -f "$app/.fail-once"
	echo "Error: Unable to register $app"
	exit 1
fi
echo "OK"
exit 0
"""

LS_REBUILD_STUB = """#!/bin/sh
echo "ls_rebuild $*" >> "$LS_REBUILD_LOG"
exit 0
"""

PLUTIL_STUB = r'''#!__PYTHON__
import plistlib
import sys


def main(argv):
    if len(argv) < 2:
        return 1
    command = argv[1]
    if command == "-create":
        with open(argv[3], "wb") as fh:
            plistlib.dump({}, fh)
        return 0
    if command in ("-replace", "-insert"):
        key, flag, value, path = argv[2], argv[3], argv[4], argv[5]
        if flag != "-string":
            return 1
        try:
            with open(path, "rb") as fh:
                data = plistlib.load(fh)
        except Exception:
            return 1
        if command == "-replace" and key not in data:
            return 1
        if command == "-insert" and key in data:
            return 1
        data[key] = value
        with open(path, "wb") as fh:
            plistlib.dump(data, fh)
        return 0
    if command in ("-p", "-lint"):
        try:
            with open(argv[2], "rb") as fh:
                data = plistlib.load(fh)
        except Exception:
            return 1
        if command == "-p":
            for key, value in data.items():
                print('    "%s" => %s' % (key, value))
        return 0
    return 1


sys.exit(main(sys.argv))
'''.replace('__PYTHON__', sys.executable)


def write(path, text, mode=0o644):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")
    path.chmod(mode)


def app_tree(root, where, name, binary_mode=0o755, fail_once=False, bundle_id="com.hakios.miremote"):
    """An .app with a binary and an Info.plist under root/where/name."""
    app = root / where / name
    write(app / "Info.plist",
          '<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0"><dict>'
          "<key>CFBundleIdentifier</key><string>%s</string></dict></plist>\n" % bundle_id)
    write(app / "MiRemote" if name == "MiRemote.app" else app / "binary",
          "#!/bin/sh\nexit 0\n", binary_mode)
    if fail_once:
        (app / ".fail-once").write_text("", encoding="utf-8")
    return app


def build_root(root, *, redwood_source, applications_source=True, jb_apps_dir=True,
               stale_copy=False, plutil=True, seed=None, existing_vp=None, fail_first=""):
    (root / HKM).parent.mkdir(parents=True, exist_ok=True)
    if jb_apps_dir:
        (root / JB_APPS).mkdir(parents=True, exist_ok=True)
    for name in ("BrawlStars.app", "Filza.app", "Sileo.app"):
        if (root / JB_APPS).is_dir():
            app_tree(root, JB_APPS, name, binary_mode=0o755,
                     fail_once=(name == fail_first), bundle_id="com.example." + name[:-4])
    if applications_source:
        # mode 0700 on purpose: the copy must normalise it to 0755
        app_tree(root, "Applications", "MiRemote.app", binary_mode=0o700)
    if redwood_source:
        app_tree(root, "redwood/Applications", "MiRemote.app", binary_mode=0o700)
    if stale_copy:
        stale = app_tree(root, JB_APPS, "MiRemote.app", binary_mode=0o700)
        write(stale / "STALE", "old\n")
        old = time.time() - 7200          # a copy from an earlier boot: the source is newer
        for path in (stale, stale / "MiRemote"):
            os.utime(path, (old, old))
    if seed is not None:
        write(root / "redwood/etc/com.apple.VideoProcessing.plist", seed)
    if existing_vp is not None:
        write(root / VP, existing_vp)
    bin_dir = root / "var/jb/bin"
    write(bin_dir / "sleep", "#!/bin/sh\nexit 0\n", 0o755)
    write(root / "var/jb/usr/bin/uicache", UICACHE_STUB, 0o755)
    write(root / "redwood/bin/ls_rebuild", LS_REBUILD_STUB, 0o755)
    if plutil:
        write(root / "var/jb/usr/bin/plutil", PLUTIL_STUB, 0o755)
    return root


def run_script(root, script):
    rewritten = ABSPATH_RE.sub(str(root).rstrip("/") + "/", script)
    path = root / "run.sh"
    path.write_text(rewritten, encoding="utf-8")
    env = {
        "PATH": "/usr/bin:/bin",
        "HOME": str(root),
        "UICACHE_LOG": str(root / "uicache.log"),
        "LS_REBUILD_LOG": str(root / "ls_rebuild.log"),
    }
    proc = subprocess.run(["/bin/sh", str(path)], capture_output=True, text=True, env=env, timeout=180)
    if VERBOSE:
        print("--- %s ---\n%s%s" % (path, proc.stdout, proc.stderr))
    return rewritten, proc


def read_log(path):
    return path.read_text(encoding="utf-8") if path.is_file() else ""


def test_mock_runs(script):
    with tempfile.TemporaryDirectory(prefix="f32mock-") as tmp:
        # --- C1: fresh tree, no /redwood copy, no seed, no plutil -----------------------------
        root = Path(tmp) / "c1"
        build_root(root, redwood_source=False, jb_apps_dir=False, plutil=False)
        rewritten, proc = run_script(root, script)
        check("C1: mock path rewriting left no real absolute prefix",
              not re.search(r'(?<![\w/$-])/(?:var/jb/|var/mobile/|private/preboot/|redwood/|Applications/)', rewritten),
              "unrewritten absolute path in the mock script")
        eq("C1: exit status", proc.returncode, 0)
        apps = root / JB_APPS
        check("C1: jb-rw/Applications was created", apps.is_dir())
        target = apps / "MiRemote.app"
        check("C1: MiRemote.app is in jb-rw/Applications", target.is_dir())
        binary = target / "MiRemote"
        check("C1: the binary is there", binary.is_file())
        if binary.is_file():
            eq("C1: the binary is 0755", stat.S_IMODE(binary.stat().st_mode), 0o755)
            check("C1: the binary is executable by all", binary.stat().st_mode & 0o111 == 0o111)
        info = target / "Info.plist"
        check("C1: Info.plist came along and is world readable",
              info.is_file() and stat.S_IMODE(info.stat().st_mode) & 0o444 == 0o444)
        eq("C1: the 0700 source mode was normalised", stat.S_IMODE(binary.stat().st_mode) if binary.is_file() else -1, 0o755)
        check("C1: no staging leftovers",
              not (apps / ".MiRemote.app.new").exists() and not (apps / ".MiRemote.app.old").exists())
        uicache = read_log(root / "uicache.log")
        check("C1: MiRemote.app went to uicache -p",
              "uicache -p %s" % target in uicache, uicache)
        check("C1: no other .app was invented",
              sorted(p.name for p in apps.iterdir() if p.suffix == ".app" and not p.name.startswith(".")) == ["MiRemote.app"],
              repr(sorted(p.name for p in apps.iterdir())))
        check("C1: MiRemote.app was registered on the first try",
              "jbreg: REGISTERED: %s (try 1)" % target in proc.stdout, proc.stdout[-2000:])
        check("C1: one application registered", "jbreg: 1 application(s) registered" in proc.stdout)
        check("C1: ls_rebuild fallback for com.hakios.miremote",
              "--app=com.hakios.miremote" in read_log(root / "ls_rebuild.log"))
        vp = root / VP
        check("C1: the VideoProcessing plist was written", vp.is_file())
        if vp.is_file():
            data = plistlib.load(open(vp, "rb"))
            eq("C1: threading", data.get("threading"), "auto")
            eq("C1: max-threads", data.get("max-threads"), "7")
        check("C1: HakiosMetal.clients says BrawlStars",
              (root / HKM).is_file() and (root / HKM).read_text().strip() == "BrawlStars")
        check("C1: VideoProcessing reported as seeded by hand",
              "no plutil ran" in proc.stdout)

        # --- C2: /redwood wins, stale copy replaced, seed fixed up by plutil, retry -----------
        root = Path(tmp) / "c2"
        build_root(root, redwood_source=True, stale_copy=True, plutil=True,
                   seed='<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0"><dict>'
                        "<key>threading</key><string>1</string>"
                        "<key>max-threads</key><string>4</string></dict></plist>\n",
                   fail_first="Sileo.app")
        rewritten, proc = run_script(root, script)
        eq("C2: exit status", proc.returncode, 0)
        target = root / JB_APPS / "MiRemote.app"
        check("C2: the stale copy is gone",
              not (target / "STALE").exists())
        check("C2: the copy came from /redwood/Applications",
              ("jbreg: COPIED: %s -> %s" % (root / "redwood/Applications/MiRemote.app", target)) in proc.stdout,
              proc.stdout[:2000])
        eq("C2: the binary is 0755", stat.S_IMODE((target / "MiRemote").stat().st_mode), 0o755)
        data = plistlib.load(open(root / VP, "rb"))
        eq("C2: the seeded threading was replaced", data.get("threading"), "auto")
        eq("C2: the seeded max-threads was replaced", data.get("max-threads"), "7")
        check("C2: the plutil readback was logged",
              "jbreg: VideoProcessing:" in proc.stdout and '"max-threads" => 7' in proc.stdout,
              proc.stdout[-1500:])
        check("C2: the Sileo retry worked",
              "jbreg: try 1 %s: Error" % (root / JB_APPS / "Sileo.app") in proc.stdout
              and "(try 2)" in proc.stdout)
        check("C2: MiRemote.app is still registered",
              "jbreg: REGISTERED: %s (try 1)" % target in proc.stdout)

        # --- C3: second run is idempotent ----------------------------------------------------
        proc2 = subprocess.run(["/bin/sh", str(root / "run.sh")], capture_output=True, text=True,
                               env={"PATH": "/usr/bin:/bin", "HOME": str(root),
                                    "UICACHE_LOG": str(root / "uicache.log"),
                                    "LS_REBUILD_LOG": str(root / "ls_rebuild.log"),
                                    "UICACHE_LOG": str(root / "uicache.log")}, timeout=180)
        if VERBOSE:
            print("--- %s (second run) ---\n%s" % (root / "run.sh", proc2.stdout))
        eq("C3: second run exit status", proc2.returncode, 0)
        check("C3: the copy is left alone on the second run",
              "jbreg: MiRemote.app: already in" in proc2.stdout, proc2.stdout[:1500])
        eq("C3: the binary is still 0755",
           stat.S_IMODE((root / JB_APPS / "MiRemote.app" / "MiRemote").stat().st_mode), 0o755)
        check("C3: MiRemote.app is registered again",
              "jbreg: REGISTERED: %s (try 1)" % (root / JB_APPS / "MiRemote.app") in proc2.stdout)

        # --- C4: no source anywhere: nothing copied, the rest still runs ----------------------
        root = Path(tmp) / "c4"
        build_root(root, redwood_source=False, applications_source=False, plutil=False)
        rewritten, proc = run_script(root, script)
        eq("C4: exit status", proc.returncode, 0)
        check("C4: it says nothing was copied",
              "MiRemote.app: not in" in proc.stdout and "nothing copied" in proc.stdout,
              proc.stdout)
        check("C4: the existing applications are still registered",
              "jbreg: 3 application(s) registered" in proc.stdout)
        check("C4: no MiRemote.app was invented",
              not (root / JB_APPS / "MiRemote.app").exists())


# ------------------------------------------------------------------------- D. hygiene

SECRET_PATTERNS = (
    ("AWS access key id", re.compile(r"\bAKIA[0-9A-Z]{16}\b")),
    ("GitHub token", re.compile(r"\bgh[pousr]_[A-Za-z0-9]{20,}")),
    ("OpenAI-style key", re.compile(r"\bsk-[A-Za-z0-9]{20,}")),
    ("Slack token", re.compile(r"\bxox[baprs]-[A-Za-z0-9-]{10,}")),
    ("private key block", re.compile(r"-----BEGIN [A-Z ]*PRIVATE KEY-----")),
    ("key=value credential", re.compile(r"(?i)\b(password|passwd|api[_-]?key)\s*[:=]\s*\S")),
)


def test_hygiene():
    for path in sorted(OUT.iterdir()):
        if not path.is_file():
            continue
        try:
            text = path.read_text(encoding="utf-8")
        except UnicodeDecodeError:
            continue
        hits = [label for label, pattern in SECRET_PATTERNS if pattern.search(text)]
        check("D: %s carries no credential-shaped string" % path.name, not hits, repr(hits))
    names = sorted(path.name for path in OUT.iterdir() if path.is_file())
    check("D: no stray cache files in out/",
          not [name for name in names if name.endswith((".pyc", ".swp", "~"))], repr(names))
    check("D: no __pycache__ in out/", not (OUT / "__pycache__").exists())
    check("D: out/ holds exactly the deliverables",
          names == sorted(["com.hakios.jbreg.plist", "com.apple.replayd.i16.plist",
                           "com.apple.replayd.i16.enc.plist", "test_f32_i16.py",
                           "USB-DROP-AUDIT.md", "SUMMARY.md"]), repr(names))


def main():
    print("f32/w4 verification: %s" % OUT)
    if not all(path.is_file() for path in (JBREG, REPLAYD)):
        check("precondition: both plists exist", False)
        return 1

    test_plist_validity()
    script = embedded_script()
    test_shell_syntax(script)
    test_mock_runs(script)
    test_hygiene()

    failures = [name for name, ok, _ in _results if not ok]
    print("\n%d checks, %d failed" % (len(_results), len(failures)))
    if failures:
        for name in failures:
            print("  FAILED: %s" % name)
        return 1
    print("PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
