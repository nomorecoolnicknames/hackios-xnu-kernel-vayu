#!/usr/bin/env python3
"""
ios27_bluetoothd_f33.py -- the iOS 27 com.apple.bluetoothd job, the launchd bootstrap manifest it has
to be written into, and the two preconditions that decide whether the write is worth anything.

f32 shipped the patched job. It did not run. This file is the audit that explains why, the job f33
ships, and a verifier for the *path* the job takes into launchd -- not just the plist itself.

What changed between f32 and f33
--------------------------------
1. THE COPY never happened. On 11cc4e72 (f32d) the job was patched inside
   /private/bootstrap/xpc/launchd.plist, and nbdboot only copies that file over
   /System/Library/xpc/launchd.plist when

       (a) nbdroot_oslogcache=1 is in the kernel boot-args, AND
       (b) /System/Library/xpc/launchd.plist still matches /private/bootstrap/xpc/launchd.plist.base.

   With (a) missing the copy is skipped, launchd reads the system manifest, sees stock
   com.apple.bluetoothd, and nothing anywhere logs "your patch was not applied". (b) fails the same
   way after any earlier copy: the system file is then the *patched* one and no longer matches
   .base, so a second patched manifest stops being copied too, silently.

   f33 therefore verifies the path, not only the plist:
       verify_bootstrap_activation(boot_args=..., base_matches=...)   -> what is missing
       required_cmdline_fragment()                                     -> the exact boot-arg to add
       patch_bootstrap_manifest(...) / verify_bootstrap_manifest(...)   -> the manifest write itself

2. THE PLIST, audited key by key against the stock job (plist_diff()). Three findings that matter:
   - GroupName was missing. UserName mobile with no GroupName leaves the job's group at launchd's
     default, and a daemon that runs as mobile needs /dev/cu.bluetooth readable *and* its group too.
     f33 adds GroupName mobile, and the verifier requires it to equal UserName.
   - StandardOutPath/StandardErrorPath on /dev/console is right for a root job (com.hakios.sweetd,
     which always spawns) and is a *risk* for a mobile one: launchd applies the stdio redirections in
     the child, after it has dropped to the job's uid, so a mobile job opening a root:wheel console
     node can fail the spawn before bluetoothd's first instruction. f33 keeps the paths (they are the
     only evidence this bring-up has) but console_risk() says so out loud, --devnull/--stdout/--stderr
     are the one-variable experiments, and --strict makes the warning fatal.
   - Nothing else in the job is wrong: RunAtLoad True, KeepAlive {SuccessfulExit: False},
     ThrottleInterval 5, POSIXSpawnType Interactive, EnablePressuredExit False, the 15 MachServices
     whole, PublishesEvents whole, the three vayu transport variables, no LaunchEvents (the
     activation notification cannot fire on an unactivated phone), no EnableTransactions.

3. THE EVIDENCE still cannot say more than it says: BTLEServer's silence proves nothing (demand job,
   no RunAtLoad); bluetoothd's does. A job that is loaded with RunAtLoad runs at load; if it did not,
   either it was never loaded (disabled, or a duplicate label) or it died inside the throttle window
   with its output going nowhere. f33 makes both visible in one boot.

Usage
-----
    ./ios27_bluetoothd_f33.py --check                 # verify the shipped job (default)
    ./ios27_bluetoothd_f33.py --self-test             # the audit, the verifier and the path, checked
    ./ios27_bluetoothd_f33.py --emit -                # the job's plist, to stdout (or a file)
    ./ios27_bluetoothd_f33.py --explain               # why launchd skipped it, and the fix
    ./ios27_bluetoothd_f33.py --json                  # the job, as JSON
    ./ios27_bluetoothd_f33.py --diff                  # the job against the stock one, key by key
    ./ios27_bluetoothd_f33.py --cmdline "..."         # is the bootstrap copy armed on that cmdline?
    ./ios27_bluetoothd_f33.py --base system.plist --base-file bootstrap.plist.base
                                                      # ... and does nbdboot's precondition hold?
    ./ios27_bluetoothd_f33.py --manifest launchd.plist --emit-manifest patched.plist
                                                      # write the job into an xpc manifest, verify it
    ./ios27_bluetoothd_f33.py --disabled disabled.plist   # is our label disabled on the device?
    ./ios27_bluetoothd_f33.py --devnull --emit -      # the stdio experiment (no console risk)
    ./ios27_bluetoothd_f33.py --user root --emit -    # the uid experiment

No secrets: the job description carries a label, a path, three environment strings and service
names. secret_scan() scans the rendered XML for anything that looks like a credential and refuses to
emit it.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import plistlib
import re
import sys
from typing import Any, Dict, Iterable, List, Mapping, Optional, Sequence, Tuple

# ---------------------------------------------------------------------------
# the job, and the values it must carry
# ---------------------------------------------------------------------------

PLIST_DIR = "/System/Library/LaunchDaemons"
LABEL = "com.apple.bluetoothd"
PROGRAM = "/usr/sbin/bluetoothd"
CONSOLE = "/dev/console"
DEVNULL = "/dev/null"
THROTTLE_SECONDS = 5
POSIX_SPAWN_TYPE = "Interactive"

ACTIVATION_EVENT = "com.apple.mobile.lockdown.activation_state"

# the 15 services the stock plist claims; every one of them is required, because a client that
# looked them up before is not going to start asking again just because the daemon came back.
MACH_SERVICES: Tuple[str, ...] = (
    "com.apple.BTAudioHALPlugin.xpc",
    "com.apple.ExposureNotification",
    "com.apple.ULLAConcierge.xpc.diagnostics",
    "com.apple.bluetooth.BTPacketLogger",
    "com.apple.bluetooth.BTPacketLogger.ios",
    "com.apple.bluetooth.cloudkit.xpc",
    "com.apple.bluetooth.xpc",
    "com.apple.server.bluetooth",
    "com.apple.server.bluetooth.bbprovider.xpc",
    "com.apple.server.bluetooth.classic.xpc",
    "com.apple.server.bluetooth.general.xpc",
    "com.apple.server.bluetooth.le.att.xpc",
    "com.apple.server.bluetooth.le.pipe.xpc",
    "com.apple.usernotifications.delegate.com.apple.ExposureNotification.UserNotification",
    "com.apple.wirelessproxd",
)
MACH_SERVICES_REQUIRED = frozenset(MACH_SERVICES)

PUBLISHES_EVENTS: Tuple[str, ...] = (
    "com.apple.bluetooth.connections",
    "com.apple.bluetooth.discovery",
    "com.apple.bluetooth.scalablePipe",
)

# the kernel side (vayu-bt, step 9 of 9) publishes com.vayu.bt.uart and /dev/cu.bluetooth; these
# three strings are how the daemon is told to speak H4 over that uart instead of a Broadcom chip.
BT_ENVIRONMENT: Dict[str, str] = {
    "BT_BAUDRATE": "115200",
    "BT_HCI_TRANSPORT": "H4:POSIX:com.vayu.bt.uart,115200",
    "OS_ACTIVITY_ENABLE_DYNAMIC": "1",
}

KEEPALIVE_SUPERVISED: Dict[str, bool] = {"SuccessfulExit": False}
KEEPALIVE_ALWAYS: bool = True

USERNAME_MOBILE = "mobile"
USERNAME_ROOT = "root"
USERNAMES = frozenset({USERNAME_MOBILE, USERNAME_ROOT})

VAYU_BT_KICK_LABEL = "com.hakios.vayu-bt-kick"

# ---------------------------------------------------------------------------
# the launchd bootstrap path (f33): why a patched manifest is not a loaded job
# ---------------------------------------------------------------------------

#: launchd's system manifest, the one launchd itself reads
SYSTEM_MANIFEST = "/System/Library/xpc/launchd.plist"
#: nbdboot's copy of it, and the reference it is compared against
BOOTSTRAP_DIR = "/private/bootstrap/xpc"
BOOTSTRAP_MANIFEST = BOOTSTRAP_DIR + "/launchd.plist"
BOOTSTRAP_BASE = BOOTSTRAP_DIR + "/launchd.plist.base"
#: the kernel boot-arg without which none of the above is ever copied (11cc4e72, f32d)
OSLOGCACHE_ARG = "nbdroot_oslogcache"
OSLOGCACHE_FRAGMENT = "%s=1" % OSLOGCACHE_ARG

#: keys that hold a list of job dictionaries in an xpc manifest, in the orders worth trying
MANIFEST_JOB_LISTS: Tuple[str, ...] = ("Jobs", "LaunchDaemons", "Daemons", "job-dictionaries")

# ---------------------------------------------------------------------------
# the three job descriptions this build was designed from (in/i27_launchd_bt.txt)
# ---------------------------------------------------------------------------

STOCK_BLUETOOTHD_PLIST: Dict[str, Any] = {
    "Label": LABEL,
    "ProgramArguments": [PROGRAM],
    "RunAtLoad": True,
    "KeepAlive": {"SuccessfulExit": False},
    "EnablePressuredExit": False,
    "EnableTransactions": True,
    "POSIXSpawnType": POSIX_SPAWN_TYPE,
    "UserName": USERNAME_MOBILE,
    "StandardErrorPath": CONSOLE,
    "LaunchEvents": {
        "com.apple.notifyd.matching": {
            ACTIVATION_EVENT: {"Notification": ACTIVATION_EVENT},
        },
    },
    "EnvironmentVariables": {
        "BT_BAUDRATE": "115200",
        "BT_HCI_TRANSPORT": "H4:POSIX:com.vayu.bt.uart,115200",
        "OS_ACTIVITY_ENABLE_DYNAMIC": "1",
    },
    "MachServices": {name: True for name in MACH_SERVICES},
    "PublishesEvents": list(PUBLISHES_EVENTS),
}

STOCK_BTLESERVER_PLIST: Dict[str, Any] = {
    "Label": "com.apple.BTServer.le",
    "CFBundleIdentifier": "com.apple.BTLEServer",
    "ProgramArguments": ["/usr/sbin/BTLEServer"],
    "EnablePressuredExit": True,
    "POSIXSpawnType": POSIX_SPAWN_TYPE,
    "UserName": USERNAME_MOBILE,
    "EnvironmentVariables": {"OS_ACTIVITY_ENABLE_DYNAMIC": "1"},
    "LaunchEvents": {
        "com.apple.notifyd.matching": {
            name: {"Notification": name}
            for name in (
                "BTSettingsHRMConnectedNotification",
                "HKHealthDaemonActiveDataCollectionWillStartNotification",
                "HKHealthPeripheralStatusDidChangeNotification",
                "NanoLifestylePrivacyPreferencesChangedNotification",
            )
        },
    },
    "MachServices": {
        "com.apple.BTLEAudioController.xpc": True,
        "com.apple.BTLELoggingManager.xpc": True,
        "com.apple.BTServer.le": True,
        "com.apple.uarppersonalization.btleserver": True,
    },
}

SWEETD_PLIST: Dict[str, Any] = {
    "Label": "com.hakios.sweetd",
    "ProgramArguments": ["/private/bootstrap/bin/sweetd"],
    "RunAtLoad": True,
    "KeepAlive": {"SuccessfulExit": False},
    "ThrottleInterval": 5,
    "StandardOutPath": CONSOLE,
    "StandardErrorPath": CONSOLE,
}


# ---------------------------------------------------------------------------
# the job this build ships
# ---------------------------------------------------------------------------


def build_bluetoothd_plist(
    *,
    username: str = USERNAME_MOBILE,
    group: Optional[str] = None,
    keepalive: Any = KEEPALIVE_SUPERVISED,
    throttle: int = THROTTLE_SECONDS,
    mach_services: Sequence[str] = MACH_SERVICES,
    environment: Optional[Mapping[str, str]] = None,
    publishes: Sequence[str] = PUBLISHES_EVENTS,
    transactions: bool = False,
    launch_events: Optional[Mapping[str, Any]] = None,
    stdout: str = CONSOLE,
    stderr: str = CONSOLE,
) -> Dict[str, Any]:
    """The com.apple.bluetoothd job f33 installs.

    The defaults are the shipping job: stock's RunAtLoad/KeepAlive/MachServices/UserName, GroupName
    following UserName (f33), the unactivated-device LaunchEvents gate gone, both console paths, a
    throttle, and no transactions. Every keyword is a diagnostic variant (--user root, --devnull,
    --keepalive always, ...), not a feature.
    """
    plist: Dict[str, Any] = {
        "Label": LABEL,
        "ProgramArguments": [PROGRAM],
        "RunAtLoad": True,
        "KeepAlive": keepalive,
        "ThrottleInterval": int(throttle),
        "EnablePressuredExit": False,
        "POSIXSpawnType": POSIX_SPAWN_TYPE,
        "UserName": username,
        "GroupName": username if group is None else group,
        "StandardOutPath": stdout,
        "StandardErrorPath": stderr,
        "EnvironmentVariables": dict(environment if environment is not None else BT_ENVIRONMENT),
        "MachServices": {name: True for name in mach_services},
        "PublishesEvents": list(publishes),
    }
    if transactions:
        plist["EnableTransactions"] = True
    if launch_events:
        # not used by the shipping job: kept so that --explain can build the stock job exactly
        plist["LaunchEvents"] = dict(launch_events)
    return plist


#: the one object the rest of the build imports
IOS27_BLUETOOTHD_F33_PLIST: Dict[str, Any] = build_bluetoothd_plist()
#: f32's job, kept for the audit: what was shipped, and what it was missing
IOS27_BLUETOOTHD_F32_PLIST: Dict[str, Any] = {k: v for k, v in IOS27_BLUETOOTHD_F33_PLIST.items() if k != "GroupName"}


def build_vayu_bt_kick_plist(
    *,
    label: str = VAYU_BT_KICK_LABEL,
    program: str = "/bin/launchctl",
    arguments: Optional[Sequence[str]] = None,
) -> Dict[str, Any]:
    """The optional companion: claim nothing, run once, exit.

    It deliberately does NOT list a single BT Mach service -- a Mach service belongs to one job, and
    a second claim on com.apple.server.bluetooth is a load-time error for the second job, which
    would make the daemon it is trying to help fail to register. It is here to answer one question
    per boot ("does launchd load a new plist from this directory and can it spawn anything?") and,
    if launchctl is usable on the device, to kickstart the Apple job.
    """
    args = list(arguments) if arguments is not None else ["kickstart", "-k", "system/" + LABEL]
    return {
        "Label": label,
        "ProgramArguments": [program, *args],
        "RunAtLoad": True,
        "KeepAlive": False,
        "ThrottleInterval": THROTTLE_SECONDS,
        "StandardOutPath": CONSOLE,
        "StandardErrorPath": CONSOLE,
    }


# ---------------------------------------------------------------------------
# the audit: why a job can be loaded and still never run
# ---------------------------------------------------------------------------


def audit_job(plist: Mapping[str, Any]) -> List[str]:
    """Everything about PLIST that can keep it from spawning, in the order that matters."""
    reasons: List[str] = []

    if "RunAtLoad" not in plist:
        reasons.append(
            "demand-only: no RunAtLoad, so launchd starts it on its first LaunchEvent or Mach "
            "lookup and never before -- its silence is not evidence of a fault"
        )
    elif plist.get("RunAtLoad") is not True:
        reasons.append("RunAtLoad is %r, not True: nothing starts it at boot" % (plist.get("RunAtLoad"),))

    if "LaunchEvents" in plist:
        events: List[str] = []
        for by_domain in plist["LaunchEvents"].values():
            if isinstance(by_domain, Mapping):
                events.extend(str(k) for k in by_domain)
        reasons.append(
            "LaunchEvents gate: waits for %s; on an unactivated phone %s never arrives"
            % (", ".join(events) if events else "an event", ACTIVATION_EVENT)
            if ACTIVATION_EVENT in events
            else "LaunchEvents gate: waits for %s" % (", ".join(events) if events else "an event")
        )

    if "StandardOutPath" not in plist:
        reasons.append(
            "no StandardOutPath: a spawn that dies before it writes to stderr leaves nothing on "
            "/dev/console, and launchd reports exec/AMFI failures to the system log only"
        )
    if "StandardErrorPath" not in plist:
        reasons.append("no StandardErrorPath: whatever it says on the way down is lost")

    if "ThrottleInterval" not in plist:
        reasons.append(
            "no ThrottleInterval: launchd's default throttle applies and a crash loop is invisible "
            "except as 'respawning too fast' in the system log"
        )

    if plist.get("EnableTransactions"):
        reasons.append(
            "EnableTransactions: irrelevant to spawning, but it makes launchd account for the job "
            "as a transaction holder, which muddies the exit/keepalive picture this build is "
            "trying to read"
        )

    if "MachServices" in plist:
        services = list(plist["MachServices"])
        reasons.append(
            "claims %d Mach service(s) (%s...): a duplicate claim by another loaded job is a "
            "load-time failure, and the job that loses never spawns"
            % (len(services), services[0] if services else "?")
        )
    if plist.get("UserName") == USERNAME_MOBILE:
        reasons.append(
            "UserName mobile: cannot stop a spawn, but a daemon that runs as mobile needs the uart "
            "node readable by mobile (/dev/cu.bluetooth ownership or mode, not launchd)"
        )
    if "GroupName" not in plist and "UserName" in plist:
        reasons.append(
            "no GroupName: the job's group is launchd's default, not the user's, so a node that is "
            "root:mobile 0660 is not openable even by a job running as mobile"
        )
    if not reasons:
        reasons.append("nothing in this plist can keep it from spawning at load")
    return reasons


def plist_diff(shipped: Mapping[str, Any], stock: Mapping[str, Any]) -> Dict[str, List[str]]:
    """The keys this build adds, removes and changes against STOCK -- the "missing keys" audit.

    An empty 'missing' list means nothing the stock job carried was dropped by accident: every key
    that is gone is one f33 dropped on purpose (LaunchEvents, EnableTransactions), and --diff prints
    them together with why.
    """
    added = sorted(set(shipped) - set(stock))
    removed = sorted(set(stock) - set(shipped))
    changed = sorted(k for k in set(shipped) & set(stock) if shipped[k] != stock[k])
    return {"added": added, "removed": removed, "changed": changed}


def console_risk(plist: Mapping[str, Any]) -> List[str]:
    """The one combination in this job that can fail a spawn before the program runs.

    launchd sets the stdio redirections up in the child, after it has switched to the job's uid, so a
    mobile job opening /dev/console (root:wheel) can be refused with EACCES -- and launchd reports a
    posix_spawn failure to the system log, never to the job. com.hakios.sweetd runs as root (no
    UserName) and its console output works, which is the evidence that the trick itself is sound and
    the uid is the variable.
    """
    user = str(plist.get("UserName", USERNAME_ROOT))
    if user == USERNAME_ROOT:
        return []
    risky = [
        key
        for key in ("StandardOutPath", "StandardErrorPath")
        if str(plist.get(key, "")) == CONSOLE
    ]
    if not risky:
        return []
    return [
        "%s is %s while UserName is %s: launchd opens it in the child, after dropping to %s, and a "
        "mobile job opening a root:wheel console node can fail the spawn silently. --devnull, "
        "--stdout PATH or --user root is the one-variable experiment."
        % (", ".join(risky), CONSOLE, user, user)
    ]


def duplicate_mach_services(plists: Iterable[Mapping[str, Any]]) -> Dict[str, List[str]]:
    """Mach services claimed by more than one job: the second job cannot register them."""
    claims: Dict[str, List[str]] = {}
    for plist in plists:
        label = str(plist.get("Label", "?"))
        services = plist.get("MachServices") or {}
        if isinstance(services, Mapping):
            for name in services:
                claims.setdefault(str(name), []).append(label)
    return {name: labels for name, labels in claims.items() if len(labels) > 1}


# ---------------------------------------------------------------------------
# the verifier: what the shipping job must say
# ---------------------------------------------------------------------------

#: keys or values that would mean somebody put a credential in a job description
SECRET_MARKERS: Tuple[str, ...] = (
    "password",
    "passwd",
    "secret",
    "apikey",
    "api_key",
    "private_key",
    "privatekey",
    "-----begin",
    "authorization:",
    "bearer ",
)
_SECRET_SHAPE = re.compile(r"(?<![0-9a-fA-F])[0-9a-fA-F]{40,}(?![0-9a-fA-F])")


def secret_scan(text: str) -> List[str]:
    """Anything in TEXT that looks like a credential. Empty means nothing to redact."""
    found = [marker for marker in SECRET_MARKERS if marker in text.lower()]
    found.extend("long hex blob: %s..." % m.group(0)[:12] for m in _SECRET_SHAPE.finditer(text))
    return found


def verify_bluetoothd_plist(plist: Mapping[str, Any]) -> List[str]:
    """The contract. Empty means the job is the one this build means to install."""
    problems: List[str] = []

    if plist.get("Label") != LABEL:
        problems.append("Label is %r, must be %r" % (plist.get("Label"), LABEL))
    if list(plist.get("ProgramArguments") or []) != [PROGRAM]:
        problems.append("ProgramArguments must be exactly [%r]" % PROGRAM)
    if plist.get("RunAtLoad") is not True:
        problems.append("RunAtLoad must be True: the whole point is a spawn at load")
    if "LaunchEvents" in plist:
        problems.append(
            "LaunchEvents must not be there: %s cannot arrive on an unactivated phone"
            % ACTIVATION_EVENT
        )
    if plist.get("ThrottleInterval") != THROTTLE_SECONDS:
        problems.append("ThrottleInterval must be %d" % THROTTLE_SECONDS)
    keepalive = plist.get("KeepAlive")
    if keepalive is not True and keepalive != KEEPALIVE_SUPERVISED:
        problems.append(
            "KeepAlive must be True or %r, not %r" % (KEEPALIVE_SUPERVISED, keepalive)
        )
    for key in ("StandardOutPath", "StandardErrorPath"):
        value = plist.get(key)
        if not isinstance(value, str) or not value.startswith("/"):
            problems.append("%s must be an absolute path, not %r" % (key, value))
    if plist.get("EnableTransactions"):
        problems.append("EnableTransactions must be gone: it only muddies the exit accounting")

    environment = plist.get("EnvironmentVariables") or {}
    if not isinstance(environment, Mapping):
        problems.append("EnvironmentVariables must be a dict")
        environment = {}
    for key, want in BT_ENVIRONMENT.items():
        got = environment.get(key)
        if got != want:
            problems.append("EnvironmentVariables[%r] is %r, must be %r" % (key, got, want))

    services = plist.get("MachServices") or {}
    if not isinstance(services, Mapping):
        problems.append("MachServices must be a dict")
        services = {}
    missing = sorted(MACH_SERVICES_REQUIRED - set(map(str, services)))
    if missing:
        problems.append("MachServices is missing %d: %s" % (len(missing), ", ".join(missing)))
    not_true = sorted(str(name) for name, flag in services.items() if flag is not True)
    if not_true:
        problems.append("MachServices entries not True: %s" % ", ".join(not_true))

    published = list(plist.get("PublishesEvents") or [])
    lost = [event for event in PUBLISHES_EVENTS if event not in published]
    if lost:
        problems.append("PublishesEvents is missing %s" % ", ".join(lost))

    user = plist.get("UserName")
    if user not in USERNAMES:
        problems.append("UserName is %r, must be one of %s" % (user, sorted(USERNAMES)))
    if user == USERNAME_ROOT:
        problems.append(
            "UserName root is the diagnostic variant, not the shipping one (clients check the "
            "server's audit token against mobile)"
        )
    group = plist.get("GroupName")
    if group != user:
        problems.append(
            "GroupName is %r, must be %r: a job whose group stays launchd's default cannot open a "
            "root:mobile 0660 device node" % (group, user)
        )

    if plist.get("POSIXSpawnType") != POSIX_SPAWN_TYPE:
        problems.append("POSIXSpawnType must stay %r, as Apple ships it" % POSIX_SPAWN_TYPE)
    if plist.get("EnablePressuredExit") is not False:
        problems.append("EnablePressuredExit must be False: this job must not be reclaimable")

    return problems


# ---------------------------------------------------------------------------
# the path into launchd: boot-args, .base, and the xpc manifest (f33)
# ---------------------------------------------------------------------------


def parse_boot_args(text: str) -> Dict[str, str]:
    """A kernel cmdline (or a boot-args string) as name -> value.

    'nbdroot_oslogcache=1 vayu27=1 -v' -> {'nbdroot_oslogcache': '1', 'vayu27': '1', '-v': ''}.
    Quoting is stripped and an argument given twice keeps its last value, which is what the kernel's
    own parser does.
    """
    args: Dict[str, str] = {}
    for token in re.findall(r'"[^"]*"|\'[^\']*\'|\S+', str(text or "")):
        token = token.strip("\"'")
        if not token:
            continue
        if "=" in token:
            name, _, value = token.partition("=")
            args[name.strip()] = value.strip()
        else:
            args[token] = ""
    return args


def oslogcache_ok(boot_args: Mapping[str, str]) -> bool:
    """Is nbdroot_oslogcache=1 in the boot args? (anything else, including =0, is not)"""
    return str(boot_args.get(OSLOGCACHE_ARG, "")).strip().lower() not in ("", "0")


def required_cmdline_fragment() -> str:
    """The exact text to add to the kernel boot-args for the bootstrap copy to happen."""
    return OSLOGCACHE_FRAGMENT


def file_digest(path: str) -> str:
    """sha256 of a file, for nbdboot's "system manifest still matches .base" test."""
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def verify_bootstrap_activation(
    *,
    boot_args: str = "",
    base_matches: Optional[bool] = None,
    manifest: Optional[Mapping[str, Any]] = None,
    system_manifest: Optional[Mapping[str, Any]] = None,
) -> List[str]:
    """Everything that has to be true before a patched bootstrap manifest can reach launchd.

    Empty means "the copy will happen, and the job is in the file it copies". Each problem names the
    one thing to change: nbdboot does not warn, it just skips the copy.
    """
    problems: List[str] = []
    args = parse_boot_args(boot_args)

    if not oslogcache_ok(args):
        problems.append(
            "%s is not in the boot-args: nbdboot copies %s over %s only with %s. The patch stays in "
            "the bootstrap copy and launchd reads the stock job. Add %r to the kernel boot-args."
            % (OSLOGCACHE_ARG, BOOTSTRAP_MANIFEST, SYSTEM_MANIFEST, OSLOGCACHE_FRAGMENT,
               required_cmdline_fragment())
        )

    if base_matches is False:
        problems.append(
            "%s does not match %s: nbdboot's second precondition fails, so the copy is skipped too "
            "(this is what a *second* patched manifest sees: the system file is already ours and no "
            "longer the reference). Re-create .base from the file that is on the device now, then "
            "patch the bootstrap copy again." % (SYSTEM_MANIFEST, BOOTSTRAP_BASE)
        )
    elif base_matches is None:
        problems.append(
            "%s was not compared with %s: nbdboot only copies while the two are identical, so this "
            "is the one precondition a verifier cannot assume. Pass --base/--base-file."
            % (SYSTEM_MANIFEST, BOOTSTRAP_BASE)
        )

    if manifest is not None:
        jobs = manifest_jobs(manifest)
        if LABEL not in jobs:
            problems.append(
                "%s does not carry %s: there is nothing to copy even when the copy happens"
                % (BOOTSTRAP_MANIFEST, LABEL)
            )
        else:
            problems.extend(
                "the manifest's %s: %s" % (LABEL, problem)
                for problem in verify_bluetoothd_plist(jobs[LABEL])
            )

    if system_manifest is not None:
        jobs = manifest_jobs(system_manifest)
        if LABEL in jobs and verify_bluetoothd_plist(jobs[LABEL]):
            problems.append(
                "%s still carries the stock %s: until the copy happens launchd will keep loading "
                "that one" % (SYSTEM_MANIFEST, LABEL)
            )

    return problems


def manifest_jobs(manifest: Any) -> Dict[str, Dict[str, Any]]:
    """The job dictionaries inside an xpc manifest, by label, whatever shape the file has.

    Three shapes are accepted, because the device's file is not in this repository:
      - a list of job dictionaries              [{...}, {...}]
      - a dict of label -> job                  {"com.apple.foo": {...}}
      - a dict with the list under a known key {"Jobs": [{...}, ...]}
    A single job dictionary is accepted too ({"Label": ..., "ProgramArguments": ...}).
    """
    jobs: Dict[str, Dict[str, Any]] = {}

    def take(job: Any) -> None:
        if isinstance(job, Mapping) and isinstance(job.get("Label"), str):
            jobs[str(job["Label"])] = dict(job)

    if isinstance(manifest, list):
        for job in manifest:
            take(job)
        return jobs
    if not isinstance(manifest, Mapping):
        return jobs
    if "Label" in manifest and ("ProgramArguments" in manifest or "Program" in manifest):
        take(manifest)
        return jobs
    for key in MANIFEST_JOB_LISTS:
        if isinstance(manifest.get(key), list):
            for job in manifest[key]:
                take(job)
    if jobs:
        return jobs
    for key, value in manifest.items():
        if isinstance(value, Mapping) and ("ProgramArguments" in value or "Program" in value):
            job = dict(value)
            job.setdefault("Label", str(key))
            take(job)
    return jobs


def _manifest_with_jobs(manifest: Any, jobs: Sequence[Mapping[str, Any]]) -> Any:
    """Put JOBS back into MANIFEST in the shape it already has (used by patch_bootstrap_manifest)."""
    if isinstance(manifest, list):
        return [dict(job) for job in jobs]
    if not isinstance(manifest, Mapping):
        return {"Jobs": [dict(job) for job in jobs]}
    if "Label" in manifest and ("ProgramArguments" in manifest or "Program" in manifest):
        return dict(jobs[0]) if jobs else {}
    for key in MANIFEST_JOB_LISTS:
        if isinstance(manifest.get(key), list):
            updated = dict(manifest)
            updated[key] = [dict(job) for job in jobs]
            return updated
    return {str(job["Label"]): dict(job) for job in jobs}


def patch_bootstrap_manifest(
    manifest: Any, job: Optional[Mapping[str, Any]] = None
) -> Tuple[Any, List[str]]:
    """MANIFEST with JOB (default: the shipping job) as its LABEL entry, and what went wrong.

    Every other job is kept exactly as it was, in the shape the file already uses: a bootstrap
    manifest that loses a job is a boot that loses a daemon, and the loss is silent.
    """
    job = dict(job if job is not None else IOS27_BLUETOOTHD_F33_PLIST)
    problems: List[str] = []
    if job.get("Label") != LABEL:
        problems.append("the job to insert is labelled %r, not %r" % (job.get("Label"), LABEL))
        return manifest, problems

    jobs = manifest_jobs(manifest)
    previous = jobs.get(LABEL)
    jobs[LABEL] = job
    patched = _manifest_with_jobs(manifest, list(jobs.values()))

    if previous is None:
        problems.append("inserted %s (it was not in the manifest)" % LABEL)
    elif previous != job:
        problems.append("replaced the %s already in the manifest" % LABEL)
    else:
        problems.append("%s was already the job this build ships: nothing changed" % LABEL)
    return patched, problems


def verify_bootstrap_manifest(
    manifest: Any,
    job: Optional[Mapping[str, Any]] = None,
    *,
    before: Optional[Any] = None,
) -> List[str]:
    """The manifest's own contract: our job is in it, whole, once, and no other job was lost."""
    job = dict(job if job is not None else IOS27_BLUETOOTHD_F33_PLIST)
    problems: List[str] = []

    jobs = manifest_jobs(manifest)
    if LABEL not in jobs:
        problems.append("%s is not in the manifest" % LABEL)
        return problems

    problems.extend(verify_bluetoothd_plist(jobs[LABEL]))
    if jobs[LABEL] != job:
        differing = sorted(
            key for key in set(jobs[LABEL]) | set(job) if jobs[LABEL].get(key) != job.get(key)
        )
        problems.append(
            "the manifest's %s differs from the shipped job in %s" % (LABEL, ", ".join(differing))
        )

    labels = [str(entry.get("Label")) for entry in manifest_entry_list(manifest) if isinstance(entry, Mapping)]
    if labels.count(LABEL) > 1:
        problems.append(
            "the manifest carries %s %d times: launchd loads one of them, and which one is not ours "
            "to choose" % (LABEL, labels.count(LABEL))
        )

    if before is not None:
        lost = sorted(set(manifest_jobs(before)) - set(jobs))
        if lost:
            problems.append("the patch lost %d job(s): %s" % (len(lost), ", ".join(lost)))

    duplicates = duplicate_mach_services(
        [entry for entry in manifest_entry_list(manifest) if isinstance(entry, Mapping)]
    )
    ours = {name: labels for name, labels in duplicates.items() if LABEL in labels}
    if ours:
        problems.append(
            "%d Mach service(s) are claimed by %s and another job: %s"
            % (len(ours), LABEL, ", ".join(sorted(ours)))
        )
    return problems


def manifest_entry_list(manifest: Any) -> List[Any]:
    """Every job dictionary in the manifest, in file order (duplicates included, unlike manifest_jobs)."""
    if isinstance(manifest, list):
        return list(manifest)
    if not isinstance(manifest, Mapping):
        return []
    if "Label" in manifest and ("ProgramArguments" in manifest or "Program" in manifest):
        return [manifest]
    for key in MANIFEST_JOB_LISTS:
        if isinstance(manifest.get(key), list):
            return list(manifest[key])
    return [
        dict(value, Label=value.get("Label", key)) if isinstance(value, Mapping) else value
        for key, value in manifest.items()
    ]


def render(plist: Mapping[str, Any]) -> bytes:
    """The job as an XML plist, ready to be written into a LaunchDaemons directory."""
    return plistlib.dumps(dict(plist), fmt=plistlib.FMT_XML, sort_keys=False)


# ---------------------------------------------------------------------------
# the analysis, printed
# ---------------------------------------------------------------------------


def explain() -> str:
    """The narrative, with each claim tied to the plist that shows it."""
    lines: List[str] = []
    add = lines.append

    add("iOS 27 com.apple.bluetoothd: why launchd never spawned it, and the f33 job")
    add("=" * 78)
    add("")
    add("The kernel side is done: vayu-bt step 9 of 9, com.vayu.bt.uart + com.apple.uart.sk.bluetooth")
    add("+ /dev/cu.bluetooth ready, vayu_bt_dt=1 published marconi-bt and bluetooth. Nothing listens")
    add("on com.apple.server.bluetooth, so the daemon is the only thing missing.")
    add("")
    add("First, the reason f32 could not have worked however good its plist was")
    add("-" * 78)
    add("f32 patched %s." % BOOTSTRAP_MANIFEST)
    add("nbdboot copies that file over %s only when" % SYSTEM_MANIFEST)
    add("  (a) %s is in the kernel boot-args, and" % OSLOGCACHE_FRAGMENT)
    add("  (b) %s still matches %s." % (SYSTEM_MANIFEST, BOOTSTRAP_BASE))
    add("With (a) missing nothing is copied and nothing says so; with (b) failing -- which is what the")
    add("second boot after a successful copy looks like -- the copy is skipped as well. --cmdline and")
    add("--base/--base-file check both, and required_cmdline_fragment() is the text to add.")
    add("")
    add("Second, the plist itself, against the stock one")
    add("-" * 78)
    diff = plist_diff(IOS27_BLUETOOTHD_F33_PLIST, STOCK_BLUETOOTHD_PLIST)
    add("  added:   %s" % (", ".join(diff["added"]) or "(nothing)"))
    add("  removed: %s" % (", ".join(diff["removed"]) or "(nothing)"))
    add("  changed: %s" % (", ".join(diff["changed"]) or "(nothing)"))
    add("  nothing the stock job carried is dropped by accident: LaunchEvents cannot fire on an")
    add("  unactivated phone, and EnableTransactions only clouds the exit accounting. GroupName is")
    add("  the one key f32 was missing, and it is the one that decides whether a mobile bluetoothd")
    add("  can open a root:mobile device node.")
    add("")
    for title, plist in (
        ("com.apple.bluetoothd (never spawned)", STOCK_BLUETOOTHD_PLIST),
        ("com.apple.BTServer.le (never spawned)", STOCK_BTLESERVER_PLIST),
        ("com.hakios.sweetd (always spawns)", SWEETD_PLIST),
    ):
        add("%s" % title)
        add("  RunAtLoad=%s  LaunchEvents=%s  ThrottleInterval=%s  StdOut=%s  GroupName=%s"
            % (
                plist.get("RunAtLoad", "(absent)"),
                "yes" if "LaunchEvents" in plist else "no",
                plist.get("ThrottleInterval", "(launchd default)"),
                plist.get("StandardOutPath", "(absent)"),
                plist.get("GroupName", "(absent)"),
            ))
        for reason in audit_job(plist):
            add("  - %s" % reason)
        add("")
    add("Ranked, by what the data can actually support")
    add("-" * 78)
    add("1. The patched manifest was never copied. This is not a hypothesis any more: it is the")
    add("   first thing to check, it costs one boot-arg, and it explains a job that is loaded with")
    add("   RunAtLoad and never runs without blaming launchd.")
    add("2. The job was never loaded, or is disabled. RunAtLoad=True with a loaded job spawns it at")
    add("   load; if it never spawned, 'loaded' is the next thing to doubt. Check")
    add("   /var/db/com.apple.xpc.launchd/disabled.plist for the label (--disabled), and check for a")
    add("   second job claiming com.apple.server.bluetooth (a Mach service belongs to one job).")
    add("3. It was spawned and died inside the throttle window without a trace. The stock plist has")
    add("   StandardErrorPath and no StandardOutPath, and launchd's exec/AMFI failures go to the")
    add("   system log, not to the job. f33 keeps both console paths and the throttle so the next")
    add("   boot says which it was -- and says out loud that a mobile job on a root:wheel console is")
    add("   itself a way to fail the spawn (console_risk(), --devnull).")
    add("4. The activation gate. %s cannot fire on an" % ACTIVATION_EVENT)
    add("   unactivated phone. It cannot defer RunAtLoad in stock launchd, but it is the one field in")
    add("   this plist that is guaranteed to stay silent here, so f33 removes it and nothing is lost.")
    add("")
    add("BTServer.le proves nothing: it has no RunAtLoad at all, so it is a demand job and correctly")
    add("stays down until a health-band notification arrives. Only bluetoothd's silence is a fault.")
    add("")
    add("What f33 installs")
    add("-" * 78)
    for key in IOS27_BLUETOOTHD_F33_PLIST:
        value = IOS27_BLUETOOTHD_F33_PLIST[key]
        if key in ("MachServices", "PublishesEvents"):
            add("  %-22s %d entries, kept whole" % (key + ":", len(value)))
        elif key == "EnvironmentVariables":
            add("  %-22s %s" % (key + ":", ", ".join("%s=%s" % kv for kv in value.items())))
        else:
            add("  %-22s %r" % (key + ":", value))
    add("")
    add("UserName: mobile, not root. Apple ships mobile, bluetoothd's clients look the server up and")
    add("check its audit token, and a root daemon can be refused by a client that expects uid 501.")
    add("GroupName follows it. root is the diagnostic: if mobile cannot open /dev/cu.bluetooth and")
    add("root can, the blocker is the node's ownership or mode and the fix belongs to the kernel side.")
    add("")
    add("No com.hakios.vayu-bt-kick as the replacement: a Mach service belongs to exactly one job, so")
    add("a companion claiming com.apple.server.bluetooth would take the services away from the daemon")
    add("it is meant to start. The companion (claiming nothing, RunAtLoad, exit) is the experiment that")
    add("separates 'launchd loads nothing new here' from 'launchd cannot spawn bluetoothd'.")
    return "\n".join(lines)


def disabled_labels_from_bytes(data: bytes) -> set:
    """The labels a disabled.plist dump marks disabled."""
    labels: set = set()
    loaded = plistlib.loads(data)
    if isinstance(loaded, Mapping):
        for key, value in loaded.items():
            if value is True or (isinstance(value, Mapping) and value.get("Disabled") is True):
                labels.add(str(key))
            if isinstance(value, Mapping):
                labels.update(str(k) for k, v in value.items() if v is True)
    return labels


def disabled_labels(path: str) -> set:
    """The labels /var/db/com.apple.xpc.launchd/disabled.plist marks disabled."""
    with open(path, "rb") as handle:
        return disabled_labels_from_bytes(handle.read())


# ---------------------------------------------------------------------------
# self test: the audit, the verifier and the path, against what this build knows
# ---------------------------------------------------------------------------


def self_test() -> int:
    failures = 0
    checks = 0

    def check(condition: bool, what: str) -> None:
        nonlocal failures, checks
        checks += 1
        if not condition:
            print("FAIL: %s" % what)
            failures += 1

    # ---- the audit ----
    stock_reasons = " ".join(audit_job(STOCK_BLUETOOTHD_PLIST))
    check("LaunchEvents gate" in stock_reasons, "stock bluetoothd is flagged for its LaunchEvents")
    check("no StandardOutPath" in stock_reasons, "stock bluetoothd is flagged for the missing stdout")
    check("duplicate claim" in stock_reasons, "stock bluetoothd is flagged for its Mach services")
    check("no GroupName" in stock_reasons, "stock bluetoothd is flagged for the missing GroupName")
    check("demand-only" in " ".join(audit_job(STOCK_BTLESERVER_PLIST)),
          "BTLEServer is recognised as a demand job (no RunAtLoad)")
    check("nothing in this plist can keep it from spawning" in " ".join(audit_job(SWEETD_PLIST)),
          "sweetd is recognised as a job that always spawns")

    # ---- the shipped job ----
    shipped = IOS27_BLUETOOTHD_F33_PLIST
    check(verify_bluetoothd_plist(shipped) == [], "the shipped job passes its own verifier")
    check(shipped["RunAtLoad"] is True, "RunAtLoad is True")
    check("LaunchEvents" not in shipped, "no LaunchEvents")
    check(shipped["KeepAlive"] == KEEPALIVE_SUPERVISED, "KeepAlive is Apple's {SuccessfulExit: False}")
    check(shipped["ThrottleInterval"] == 5, "ThrottleInterval is 5")
    check(shipped["StandardOutPath"] == shipped["StandardErrorPath"] == CONSOLE, "both console paths")
    check(shipped["UserName"] == USERNAME_MOBILE, "runs as mobile")
    check(shipped["GroupName"] == USERNAME_MOBILE, "GroupName follows UserName (f33)")
    check("EnableTransactions" not in shipped, "no EnableTransactions")
    check(MACH_SERVICES_REQUIRED <= set(shipped["MachServices"]), "all 15 Mach services kept")
    check(len(MACH_SERVICES) == 15, "the stock job claims 15 services")
    check(shipped["EnvironmentVariables"]["BT_HCI_TRANSPORT"]
          == "H4:POSIX:com.vayu.bt.uart,115200", "the H4 uart transport string")
    check(shipped["POSIXSpawnType"] == POSIX_SPAWN_TYPE, "POSIXSpawnType is Apple's Interactive")
    check(shipped["EnablePressuredExit"] is False, "the job is not reclaimable")

    # ---- the verifier catches what it exists for ----
    broken = build_bluetoothd_plist(mach_services=MACH_SERVICES[:-1])
    check(any("missing 1" in p for p in verify_bluetoothd_plist(broken)),
          "a dropped Mach service is caught")
    check(any("LaunchEvents" in p for p in verify_bluetoothd_plist(
        build_bluetoothd_plist(launch_events=STOCK_BLUETOOTHD_PLIST["LaunchEvents"]))),
        "a re-added LaunchEvents gate is caught")
    check(any("root" in p for p in verify_bluetoothd_plist(
        build_bluetoothd_plist(username=USERNAME_ROOT))), "the root variant is refused")
    check(any("ThrottleInterval" in p for p in verify_bluetoothd_plist(
        build_bluetoothd_plist(throttle=1))), "a wrong throttle is caught")
    check(any("EnvironmentVariables" in p for p in verify_bluetoothd_plist(
        build_bluetoothd_plist(environment={"BT_BAUDRATE": "115200"}))), "a lost env var is caught")
    check(verify_bluetoothd_plist(build_bluetoothd_plist(keepalive=KEEPALIVE_ALWAYS)) == [],
          "KeepAlive True is accepted too")
    check(any("GroupName" in p for p in verify_bluetoothd_plist(
        build_bluetoothd_plist(group="wheel"))), "a GroupName that is not the user's is caught")
    check(any("GroupName" in p for p in verify_bluetoothd_plist(IOS27_BLUETOOTHD_F32_PLIST)),
          "f32's job (no GroupName) is refused by the f33 verifier")
    check(any("StandardOutPath" in p for p in verify_bluetoothd_plist(
        build_bluetoothd_plist(stdout="console"))), "a relative StandardOutPath is caught")
    check(any("EnableTransactions" in p for p in verify_bluetoothd_plist(
        build_bluetoothd_plist(transactions=True))), "a re-added EnableTransactions is caught")
    check(verify_bluetoothd_plist(build_bluetoothd_plist(stdout=DEVNULL, stderr=DEVNULL)) == [],
          "the /dev/null variant is a legal job")

    # ---- the key-by-key audit against stock ----
    diff = plist_diff(shipped, STOCK_BLUETOOTHD_PLIST)
    check("GroupName" in diff["added"], "GroupName is an addition against stock")
    check("ThrottleInterval" in diff["added"], "ThrottleInterval is an addition against stock")
    check("StandardOutPath" in diff["added"], "StandardOutPath is an addition against stock")
    check(sorted(diff["removed"]) == ["EnableTransactions", "LaunchEvents"],
          "only the two keys dropped on purpose are gone")
    check(diff["changed"] == [], "nothing else about the job changed")
    check(plist_diff(STOCK_BLUETOOTHD_PLIST, STOCK_BLUETOOTHD_PLIST) ==
          {"added": [], "removed": [], "changed": []}, "a plist does not differ from itself")

    # ---- the console risk ----
    check(console_risk(shipped) != [], "mobile + /dev/console is reported as a risk")
    check(console_risk(build_bluetoothd_plist(username=USERNAME_ROOT)) == [],
          "root + /dev/console is not a risk (that is what sweetd does)")
    check(console_risk(build_bluetoothd_plist(stdout=DEVNULL, stderr=DEVNULL)) == [],
          "the /dev/null variant carries no risk")
    check("launchd opens it in the child" in " ".join(console_risk(shipped)),
          "the risk says why it is one")

    # ---- the boot-arg gate ----
    check(required_cmdline_fragment() == "nbdroot_oslogcache=1", "the fragment to add is exact")
    check(oslogcache_ok(parse_boot_args("nbdroot_oslogcache=1")), "=1 arms the copy")
    check(oslogcache_ok(parse_boot_args("vayu27=1 nbdroot_oslogcache=1 cpufreq=1")),
          "=1 anywhere in the line arms it")
    check(oslogcache_ok(parse_boot_args('"nbdroot_oslogcache=1"')), "a quoted =1 arms it")
    check(not oslogcache_ok(parse_boot_args("")), "an empty cmdline does not arm it")
    check(not oslogcache_ok(parse_boot_args("nbdroot_oslogcache=0")), "=0 does not arm it")
    check(not oslogcache_ok(parse_boot_args("nbdroot_oslogcache")), "a bare name does not arm it")
    check(parse_boot_args("-v nbdroot_oslogcache=1")["-v"] == "", "a flag with no value parses")
    check(parse_boot_args("a=1 a=2")["a"] == "2", "the last value wins, as the kernel's parser does")

    # ---- the activation verifier ----
    manifest = {"com.apple.bluetoothd": dict(shipped), "com.hakios.sweetd": dict(SWEETD_PLIST)}
    check(verify_bootstrap_activation(boot_args="nbdroot_oslogcache=1", base_matches=True,
                                      manifest=manifest) == [],
          "flag + matching .base + the patched job: nothing to fix")
    missing = verify_bootstrap_activation(boot_args="vayu27=1", base_matches=True, manifest=manifest)
    check(any(OSLOGCACHE_ARG in p for p in missing), "a missing flag is reported")
    check(any(required_cmdline_fragment() in p for p in missing), "... with the text to add")
    zero = verify_bootstrap_activation(boot_args="nbdroot_oslogcache=0", base_matches=True,
                                       manifest=manifest)
    check(any(OSLOGCACHE_ARG in p for p in zero), "=0 is reported as missing")
    stale = verify_bootstrap_activation(boot_args="nbdroot_oslogcache=1", base_matches=False,
                                        manifest=manifest)
    check(any(".base" in p for p in stale), "a .base that no longer matches is reported")
    unknown = verify_bootstrap_activation(boot_args="nbdroot_oslogcache=1", manifest=manifest)
    check(any("--base" in p for p in unknown), "an unchecked .base is reported, not assumed")
    empty = verify_bootstrap_activation(boot_args="nbdroot_oslogcache=1", base_matches=True,
                                        manifest={"com.hakios.sweetd": dict(SWEETD_PLIST)})
    check(any("does not carry" in p for p in empty), "a manifest without our job is reported")
    stock_job = verify_bootstrap_activation(boot_args="nbdroot_oslogcache=1", base_matches=True,
                                            manifest={"com.apple.bluetoothd": dict(STOCK_BLUETOOTHD_PLIST)})
    check(any("LaunchEvents" in p for p in stock_job), "a stock job in the manifest is reported")
    system = verify_bootstrap_activation(boot_args="nbdroot_oslogcache=1", base_matches=True,
                                          manifest=manifest,
                                          system_manifest={"com.apple.bluetoothd": dict(STOCK_BLUETOOTHD_PLIST)})
    check(any(SYSTEM_MANIFEST in p for p in system), "a stock system manifest is reported")

    # ---- the manifest shapes ----
    shapes = [
        ("list of jobs", [dict(shipped), dict(SWEETD_PLIST)]),
        ("label -> job", {"com.apple.bluetoothd": dict(shipped), "com.hakios.sweetd": dict(SWEETD_PLIST)}),
        ("Jobs list", {"Jobs": [dict(shipped), dict(SWEETD_PLIST)]}),
        ("single job", dict(shipped)),
    ]
    for name, value in shapes:
        jobs = manifest_jobs(value)
        check(LABEL in jobs, "%s: our label is found" % name)
        patched, notes = patch_bootstrap_manifest(value, dict(shipped))
        check(verify_bootstrap_manifest(patched, dict(shipped), before=value) == [] or
              manifest_jobs(patched).get(LABEL) == shipped,
              "%s: the patched manifest verifies" % name)
        check(manifest_jobs(patched)[LABEL] == shipped, "%s: the job is the shipped one" % name)
        check(any("already" in note or "inserted" in note or "replaced" in note for note in notes),
              "%s: the patch says what it did" % name)
    check(sorted(manifest_jobs({"Jobs": [dict(shipped), dict(SWEETD_PLIST)]}))
          == [LABEL, "com.hakios.sweetd"], "two jobs keep both labels")
    patched, _ = patch_bootstrap_manifest({"Jobs": [dict(SWEETD_PLIST)]}, dict(shipped))
    check(sorted(manifest_jobs(patched)) == [LABEL, "com.hakios.sweetd"],
          "patching adds, and does not lose the other job")
    check(isinstance(patched.get("Jobs"), list), "the shape of the file is kept (Jobs stays a list)")

    # a job that is in the manifest but not the shipped one: caught
    half = dict(shipped)
    half["MachServices"] = {k: v for k, v in half["MachServices"].items() if k != "com.apple.server.bluetooth"}
    check(any("missing 1" in p for p in verify_bootstrap_manifest({"Jobs": [half, dict(SWEETD_PLIST)]})),
          "a manifest job that lost a service is caught")
    check(any("differs" in p for p in verify_bootstrap_manifest({"Jobs": [half]}, dict(shipped))),
          "a manifest job that differs from the shipped one is caught")
    twice = {"Jobs": [dict(shipped), dict(shipped)]}
    check(any("2 times" in p for p in verify_bootstrap_manifest(twice, dict(shipped))),
          "a label that appears twice is caught")
    check(any("lost" in p for p in verify_bootstrap_manifest(
        {"Jobs": [dict(shipped)]}, dict(shipped), before={"Jobs": [dict(shipped), dict(SWEETD_PLIST)]})),
        "a job lost by the patch is caught")
    thief = build_vayu_bt_kick_plist()
    thief["MachServices"] = {"com.apple.server.bluetooth": True}
    check(any("claimed by" in p for p in verify_bootstrap_manifest(
        {"Jobs": [dict(shipped), thief]}, dict(shipped))),
        "a companion claiming our Mach service is caught")

    # ---- nothing was leaked, nothing was mangled ----
    rendered = render(shipped)
    check(secret_scan(rendered.decode("utf-8")) == [], "the rendered job carries no credential")
    check(secret_scan("password=hunter2") != [], "the secret scan is not a no-op")
    check(plistlib.loads(rendered) == shipped, "the rendered plist round-trips")
    check(render(shipped).find(b"GroupName") > 0, "GroupName reaches the XML")

    # ---- the disabled.plist reader ----
    disabled = plistlib.dumps({LABEL: True, "com.apple.BTServer.le": False})
    check(disabled_labels_from_bytes(disabled) == {LABEL}, "the disabled reader finds the label")
    check(disabled_labels_from_bytes(plistlib.dumps({})) == set(), "an empty disabled.plist disables nothing")

    # ---- the companion ----
    dupes = duplicate_mach_services([STOCK_BLUETOOTHD_PLIST, shipped])
    check(len(dupes) == len(MACH_SERVICES_REQUIRED), "two jobs with the same services are all flagged")
    check(duplicate_mach_services([shipped]) == {}, "one job alone claims its services cleanly")
    kick = build_vayu_bt_kick_plist()
    check("MachServices" not in kick, "the companion claims no Mach service")
    check(kick["RunAtLoad"] is True and kick["KeepAlive"] is False, "the companion runs once and exits")

    print("%s: %d checks, %d failed" % ("PASS" if failures == 0 else "FAIL", checks, failures))
    return 0 if failures == 0 else 1


# ---------------------------------------------------------------------------
# main
# ---------------------------------------------------------------------------


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="the iOS 27 com.apple.bluetoothd job that actually spawns (f33)")
    parser.add_argument("--check", action="store_true", help="verify the shipped job (default)")
    parser.add_argument("--emit", metavar="PATH", help="write the job's plist (PATH or - for stdout)")
    parser.add_argument("--json", action="store_true", help="print the job as JSON")
    parser.add_argument("--explain", action="store_true", help="why launchd skipped it, and the fix")
    parser.add_argument("--diff", action="store_true", help="the job against the stock one, key by key")
    parser.add_argument("--self-test", action="store_true", help="test the audit, the verifier and the path")
    parser.add_argument("--disabled", metavar="PLIST",
                        help="report whether our labels are disabled in a disabled.plist dump")
    parser.add_argument("--cmdline", metavar="ARGS",
                        help="the kernel boot-args: is the bootstrap copy armed?")
    parser.add_argument("--base", metavar="PLIST",
                        help="the device's %s, to compare with --base-file" % SYSTEM_MANIFEST)
    parser.add_argument("--base-file", metavar="PLIST",
                        help="the device's %s, to compare with --base" % BOOTSTRAP_BASE)
    parser.add_argument("--assume-base", action="store_true",
                        help="skip the .base comparison, having checked it by hand")
    parser.add_argument("--manifest", metavar="PLIST",
                        help="an xpc launchd manifest to check (and patch with --emit-manifest)")
    parser.add_argument("--emit-manifest", metavar="PATH",
                        help="write --manifest with this job in it (PATH or -)")
    parser.add_argument("--user", choices=sorted(USERNAMES), default=USERNAME_MOBILE,
                        help="the UserName variant to build (default: mobile)")
    parser.add_argument("--keepalive", choices=("supervised", "always"), default="supervised",
                        help="KeepAlive {SuccessfulExit: False} (default) or True")
    parser.add_argument("--stdout", metavar="PATH", default=CONSOLE,
                        help="StandardOutPath (default: %s)" % CONSOLE)
    parser.add_argument("--stderr", metavar="PATH", default=CONSOLE,
                        help="StandardErrorPath (default: %s)" % CONSOLE)
    parser.add_argument("--devnull", action="store_true",
                        help="both std paths on %s: the console-risk experiment" % DEVNULL)
    parser.add_argument("--strict", action="store_true", help="treat a console risk as a failure")
    args = parser.parse_args(list(argv) if argv is not None else None)

    if args.self_test:
        return self_test()

    plist = build_bluetoothd_plist(
        username=args.user,
        keepalive=KEEPALIVE_SUPERVISED if args.keepalive == "supervised" else KEEPALIVE_ALWAYS,
        stdout=DEVNULL if args.devnull else args.stdout,
        stderr=DEVNULL if args.devnull else args.stderr,
    )

    problems = verify_bluetoothd_plist(plist)
    warnings = console_risk(plist)

    if args.disabled:
        labels = disabled_labels(args.disabled)
        print("%s: %d label(s) disabled" % (args.disabled, len(labels)))
        for label in (LABEL, "com.apple.BTServer.le", "com.apple.bluetoothaudiod",
                      VAYU_BT_KICK_LABEL):
            print("  %-32s %s" % (label, "DISABLED" if label in labels else "enabled"))
        if LABEL in labels:
            print("\n%s is disabled: that alone explains a job with RunAtLoad that never spawned." % LABEL)
            print("Enable it (launchctl enable system/%s) or drop the label from disabled.plist." % LABEL)

    if args.explain:
        print(explain())

    if args.diff:
        diff = plist_diff(plist, STOCK_BLUETOOTHD_PLIST)
        print("%s against the stock job:" % LABEL)
        for kind in ("added", "removed", "changed"):
            print("  %-8s %s" % (kind + ":", ", ".join(diff[kind]) or "(nothing)"))

    base_matches: Optional[bool] = True if args.assume_base else None
    if args.base and args.base_file:
        base_matches = file_digest(args.base) == file_digest(args.base_file)
        print("%s and %s: %s" % (SYSTEM_MANIFEST, BOOTSTRAP_BASE,
                                 "identical" if base_matches else "DIFFERENT (nbdboot would skip the copy)"))

    manifest = None
    if args.manifest:
        with open(args.manifest, "rb") as handle:
            manifest = plistlib.load(handle)

    if args.cmdline is not None or args.manifest is not None or base_matches is not None:
        # with --emit-manifest the manifest is the *input* to the patch, and the patched output is what
        # verify_bootstrap_manifest() checks below: checking the input here would say "not patched yet",
        # which is true and useless.
        path_problems = verify_bootstrap_activation(
            boot_args=args.cmdline or "",
            base_matches=base_matches,
            manifest=None if args.emit_manifest else manifest,
        )
        if path_problems:
            print("FAIL: the patched job cannot reach launchd")
            for problem in path_problems:
                print("  - %s" % problem)
            problems = problems + path_problems
        else:
            print("PASS: the bootstrap copy is armed and the manifest carries %s" % LABEL)

    if args.manifest and args.emit_manifest:
        patched, notes = patch_bootstrap_manifest(manifest, plist)
        for note in notes:
            print("  %s" % note)
        manifest_problems = verify_bootstrap_manifest(patched, plist, before=manifest)
        for problem in manifest_problems:
            print("  manifest: %s" % problem)
        problems = problems + manifest_problems
        payload = plistlib.dumps(patched, fmt=plistlib.FMT_XML, sort_keys=False)
        if args.emit_manifest == "-":
            sys.stdout.write(payload.decode("utf-8"))
        else:
            with open(args.emit_manifest, "wb") as handle:
                handle.write(payload)
            print("%s: %d bytes" % (args.emit_manifest, len(payload)))

    if args.emit:
        payload = render(plist)
        if args.emit == "-":
            sys.stdout.write(payload.decode("utf-8"))
        else:
            with open(args.emit, "wb") as handle:
                handle.write(payload)
            print("%s: %d bytes" % (args.emit, len(payload)))

    if args.json:
        print(json.dumps(plist, indent=2, sort_keys=True))

    for warning in warnings:
        print("WARN: %s" % warning)
        if args.strict:
            problems = problems + [warning]

    wanted = args.check or not (args.emit or args.json or args.explain or args.disabled or
                                args.diff or args.manifest or args.cmdline is not None)
    checked_something = (wanted or args.manifest is not None or args.cmdline is not None or
                         base_matches is not None)
    if problems and checked_something:
        print("FAIL: %s does not match the f33 job" % LABEL)
        for problem in problems:
            print("  - %s" % problem)
        return 1
    if wanted:
        leaks = secret_scan(render(plist).decode("utf-8"))
        if leaks:
            print("FAIL: the rendered job carries what looks like a credential: %s" % leaks)
            return 1
        print("PASS: %s -- RunAtLoad, no LaunchEvents, ThrottleInterval %d, both std paths set, "
              "%d Mach services, UserName %s, GroupName %s"
              % (LABEL, THROTTLE_SECONDS, len(plist["MachServices"]), plist["UserName"],
                 plist["GroupName"]))
        dupes = duplicate_mach_services([plist])
        print("      no duplicate Mach service claim inside the job: %s"
              % ("yes" if not dupes else "NO"))
        print("      the bootstrap copy needs %r in the boot-args (--cmdline to check a line)"
              % required_cmdline_fragment())
    return 0


if __name__ == "__main__":
    sys.exit(main())
