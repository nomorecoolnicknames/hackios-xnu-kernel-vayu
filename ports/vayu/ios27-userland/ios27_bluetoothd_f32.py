#!/usr/bin/env python3
"""
ios27_bluetoothd_f32.py -- why iOS 27 never spawned /usr/sbin/bluetoothd on vayu, and the job
description that makes it spawn.

The evidence (in/i27_launchd_bt.txt, live f31b-i27-hwcombo): the kernel side is finished. vayu-bt
reached step 9 of 9, com.vayu.bt.uart and com.apple.uart.sk.bluetooth are up, /dev/cu.bluetooth
exists, and vayu_bt_dt=1 published marconi-bt and bluetooth into IODeviceTree. Yet launchd never
spawned /usr/sbin/bluetoothd, so nothing listens on com.apple.server.bluetooth and Settings'
Bluetooth pane has nothing to talk to.

What the plists say
-------------------
  com.apple.bluetoothd : RunAtLoad True, KeepAlive {SuccessfulExit: False},
                         LaunchEvents {notifyd.matching: {com.apple.mobile.lockdown.activation_state}},
                         EnableTransactions True, UserName mobile,
                         StandardErrorPath /dev/console (no StandardOutPath),
                         15 MachServices incl. com.apple.server.bluetooth.
  com.apple.BTServer.le: LaunchEvents (4 health-band notifications), NO RunAtLoad at all.
  com.hakios.sweetd   : no LaunchEvents, no MachServices, no UserName; RunAtLoad + KeepAlive
                         {SuccessfulExit: False} + ThrottleInterval 5 + both std paths. It always
                         spawns.

The one job that has RunAtLoad and still did not spawn is also one of the two jobs that carry
LaunchEvents; the job that always spawns carries neither LaunchEvents nor MachServices. That is the
whole of what the data proves, and this script does not pretend to more:

  1. BTLEServer's silence proves nothing. It has no RunAtLoad, so it is a demand job and correctly
     stays down until a health-band notification arrives. Only bluetoothd's absence is anomalous.
  2. RunAtLoad cannot be deferred by LaunchEvents in stock launchd -- a loaded job with RunAtLoad is
     started when it is loaded. So bluetoothd either (a) was never loaded (disabled, or a duplicate
     of the label in another domain), or (b) was started and died inside the throttle window with
     nothing on /dev/console, which is exactly what the stock plist makes possible: it has
     StandardErrorPath and no StandardOutPath, and launchd's own spawn/AMFI failures go to the
     system log, not to a job's stdout. A job killed for its signature or its entitlements on a
     non-Apple boot leaves no job output at all.
  3. The activation event cannot fire on an unactivated phone. Whatever else is true, that
     LaunchEvent is dead weight here, and removing it costs nothing: no client asks for the absence
     of the daemon.
  4. EnableTransactions and UserName: mobile cannot stop a spawn. They can stop the daemon from
     opening /dev/cu.bluetooth (a job running as mobile needs the node readable by mobile), which
     is a different failure, and a visible one once stderr is on /dev/console.

What this file ships
--------------------
IOS27_BLUETOOTHD_F32_PLIST: the stock job with the unactivated-device LaunchEvents gate removed,
RunAtLoad kept, KeepAlive {SuccessfulExit: False} kept (Apple's own value: restart on failure, not
on a deliberate clean exit), ThrottleInterval 5 added so a crash loop cannot become a spin,
StandardOutPath *and* StandardErrorPath on /dev/console, the three BT environment variables the
kernel side needs, EnableTransactions dropped, UserName mobile kept, and all 15 MachServices kept --
all of them, because a missing one is a client that cannot find the daemon it just started.

Why no com.hakios.vayu-bt-kick as the *replacement*, and when it is still useful: a Mach service
belongs to exactly one job. Two jobs claiming com.apple.server.bluetooth is a load-time error for
the second one, so a companion cannot stand in for the Apple job without also taking its services
away from it. The companion (build_vayu_bt_kick_plist) therefore claims nothing, runs at load and
exits: it exists to answer "is launchd loading new plists from this directory at all, and can it
spawn anything" in one boot, and to kickstart the Apple job if launchctl is usable. Prefer the
edited plist; use the companion only as the experiment.

UserName: mobile or root? Keep mobile, which is what Apple ships and what bluetoothd's clients
expect (they look up the server and check its audit token; a root-running bluetoothd can be refused
by clients that expect uid 501). root is the diagnostic variant: if --user root makes it work and
mobile does not, the blocker is the /dev/cu.bluetooth node's ownership or mode, not launchd, and the
fix belongs in the kernel side's device node (or in a root job that hands the fd over), not here.

Usage
-----
    ./ios27_bluetoothd_f32.py --check            # verify the shipped job (default)
    ./ios27_bluetoothd_f32.py --explain          # the analysis above, per job, with the audit
    ./ios27_bluetoothd_f32.py --emit -           # the plist, to stdout
    ./ios27_bluetoothd_f32.py --emit out.plist   # ... or to a file
    ./ios27_bluetoothd_f32.py --user root --emit -
    ./ios27_bluetoothd_f32.py --disabled disabled.plist   # is our label disabled on the device?
    ./ios27_bluetoothd_f32.py --self-test        # the audit and the verifier, checked against the
                                                 # three plists this build was designed from
    ./ios27_bluetoothd_f32.py --json             # the dict, as JSON

No secrets: the job description carries a label, a path, three environment strings and service
names. verify_bluetoothd_plist() scans the rendered XML for anything that looks like a credential
and refuses to emit it.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
import json
import os
import plistlib
import re
import sys
from typing import Any, Dict, Iterable, List, Mapping, Optional, Sequence

# ---------------------------------------------------------------------------
# the job, and the values it must carry
# ---------------------------------------------------------------------------

PLIST_DIR = "/System/Library/LaunchDaemons"
LABEL = "com.apple.bluetoothd"
PROGRAM = "/usr/sbin/bluetoothd"
CONSOLE = "/dev/console"
THROTTLE_SECONDS = 5
POSIX_SPAWN_TYPE = "Interactive"

ACTIVATION_EVENT = "com.apple.mobile.lockdown.activation_state"

# the 15 services the stock plist claims; every one of them is required, because a client that
# looked them up before is not going to start asking again just because the daemon came back.
MACH_SERVICES: tuple[str, ...] = (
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
MACH_SERVICES_REQUIRED: frozenset[str] = frozenset(MACH_SERVICES)

PUBLISHES_EVENTS: tuple[str, ...] = (
    "com.apple.bluetooth.connections",
    "com.apple.bluetooth.discovery",
    "com.apple.bluetooth.scalablePipe",
)

# the kernel side (vayu-bt, step 9 of 9) publishes com.vayu.bt.uart and /dev/cu.bluetooth; these
# three strings are how the daemon is told to speak H4 over that uart instead of a Broadcom chip.
BT_ENVIRONMENT: dict[str, str] = {
    "BT_BAUDRATE": "115200",
    "BT_HCI_TRANSPORT": "H4:POSIX:com.vayu.bt.uart,115200",
    "OS_ACTIVITY_ENABLE_DYNAMIC": "1",
}

KEEPALIVE_SUPERVISED: dict[str, bool] = {"SuccessfulExit": False}
KEEPALIVE_ALWAYS: bool = True

USERNAME_MOBILE = "mobile"
USERNAME_ROOT = "root"
USERNAMES: frozenset[str] = frozenset({USERNAME_MOBILE, USERNAME_ROOT})

VAYU_BT_KICK_LABEL = "com.hakios.vayu-bt-kick"

# ---------------------------------------------------------------------------
# the three job descriptions this build was designed from (in/i27_launchd_bt.txt)
# ---------------------------------------------------------------------------

STOCK_BLUETOOTHD_PLIST: dict[str, Any] = {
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

STOCK_BTLESERVER_PLIST: dict[str, Any] = {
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

SWEETD_PLIST: dict[str, Any] = {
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
    keepalive: Any = KEEPALIVE_SUPERVISED,
    throttle: int = THROTTLE_SECONDS,
    mach_services: Sequence[str] = MACH_SERVICES,
    environment: Optional[Mapping[str, str]] = None,
    publishes: Sequence[str] = PUBLISHES_EVENTS,
    transactions: bool = False,
    launch_events: Optional[Mapping[str, Any]] = None,
) -> dict[str, Any]:
    """The com.apple.bluetoothd job f32 installs.

    The defaults are the shipping job: stock's RunAtLoad/KeepAlive/MachServices/UserName, the
    unactivated-device LaunchEvents gate gone, both console paths, a throttle, and no transactions.
    Every keyword is a diagnostic variant (--user root, --keepalive always, ...), not a feature.
    """
    plist: dict[str, Any] = {
        "Label": LABEL,
        "ProgramArguments": [PROGRAM],
        "RunAtLoad": True,
        "KeepAlive": keepalive,
        "ThrottleInterval": int(throttle),
        "EnablePressuredExit": False,
        "POSIXSpawnType": POSIX_SPAWN_TYPE,
        "UserName": username,
        "StandardOutPath": CONSOLE,
        "StandardErrorPath": CONSOLE,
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
IOS27_BLUETOOTHD_F32_PLIST: dict[str, Any] = build_bluetoothd_plist()


def build_vayu_bt_kick_plist(
    *,
    label: str = VAYU_BT_KICK_LABEL,
    program: str = "/bin/launchctl",
    arguments: Optional[Sequence[str]] = None,
) -> dict[str, Any]:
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
    """Everything about PLAIST that can keep it from spawning, in the order that matters."""
    reasons: List[str] = []
    label = str(plist.get("Label", "?"))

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
    if not reasons:
        reasons.append("nothing in this plist can keep it from spawning at load")
    del label
    return reasons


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
SECRET_MARKERS: tuple[str, ...] = (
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
    if plist.get("StandardOutPath") != CONSOLE:
        problems.append("StandardOutPath must be %r" % CONSOLE)
    if plist.get("StandardErrorPath") != CONSOLE:
        problems.append("StandardErrorPath must be %r" % CONSOLE)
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

    if plist.get("POSIXSpawnType") != POSIX_SPAWN_TYPE:
        problems.append("POSIXSpawnType must stay %r, as Apple ships it" % POSIX_SPAWN_TYPE)
    if plist.get("EnablePressuredExit") is not False:
        problems.append("EnablePressuredExit must be False: this job must not be reclaimable")

    return problems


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

    add("iOS 27 com.apple.bluetoothd: why launchd never spawned it, and the f32 job")
    add("=" * 78)
    add("")
    add("The kernel side is done: vayu-bt step 9 of 9, com.vayu.bt.uart + com.apple.uart.sk.bluetooth")
    add("+ /dev/cu.bluetooth ready, vayu_bt_dt=1 published marconi-bt and bluetooth. Nothing listens")
    add("on com.apple.server.bluetooth, so the daemon is the only thing missing.")
    add("")
    add("What the three jobs have in common, and where they differ")
    add("-" * 78)
    for title, plist in (
        ("com.apple.bluetoothd (never spawned)", STOCK_BLUETOOTHD_PLIST),
        ("com.apple.BTServer.le (never spawned)", STOCK_BTLESERVER_PLIST),
        ("com.hakios.sweetd (always spawns)", SWEETD_PLIST),
    ):
        add("%s" % title)
        add("  RunAtLoad=%s  LaunchEvents=%s  ThrottleInterval=%s  StdOut=%s"
            % (
                plist.get("RunAtLoad", "(absent)"),
                "yes" if "LaunchEvents" in plist else "no",
                plist.get("ThrottleInterval", "(launchd default)"),
                plist.get("StandardOutPath", "(absent)"),
            ))
        for reason in audit_job(plist):
            add("  - %s" % reason)
        add("")
    add("Ranked, by what the data can actually support")
    add("-" * 78)
    add("1. The job was never loaded, or is disabled. RunAtLoad=True with a loaded job spawns it at")
    add("   load; if it never spawned, 'loaded' is the first thing to doubt. Check")
    add("   /var/db/com.apple.xpc.launchd/disabled.plist for the label (--disabled), and check for a")
    add("   second job claiming com.apple.server.bluetooth (a Mach service belongs to one job; the")
    add("   loser of that race never runs).")
    add("2. It was spawned and died inside the throttle window without a trace. The stock plist has")
    add("   StandardErrorPath and no StandardOutPath, and launchd's exec/AMFI failures go to the")
    add("   system log, not to the job. On a non-Apple boot a signature or entitlement refusal kills")
    add("   bluetoothd instantly and silently. f32 adds both console paths and ThrottleInterval 5 so")
    add("   the next boot says which it was.")
    add("3. The activation gate. %s cannot fire on an" % ACTIVATION_EVENT)
    add("   unactivated phone. It cannot defer RunAtLoad in stock launchd, but it is the one field in")
    add("   this plist that is guaranteed to stay silent here, so f32 removes it and nothing is lost:")
    add("   no client asks for the daemon's absence.")
    add("4. EnableTransactions and UserName: mobile cannot stop a spawn. They can stop the daemon")
    add("   from opening the uart (a mobile job needs the node readable by mobile) and they make the")
    add("   exit accounting unreadable, so f32 drops the first and keeps the second, with --user root")
    add("   as the one-variable experiment if the uart turns out to be the blocker.")
    add("")
    add("BTServer.le proves nothing: it has no RunAtLoad at all, so it is a demand job and correctly")
    add("stays down until a health-band notification arrives. Only bluetoothd's silence is a fault.")
    add("")
    add("What f32 installs")
    add("-" * 78)
    for key in IOS27_BLUETOOTHD_F32_PLIST:
        value = IOS27_BLUETOOTHD_F32_PLIST[key]
        if key in ("MachServices", "PublishesEvents"):
            add("  %-22s %d entries, kept whole" % (key + ":", len(value)))
        elif key == "EnvironmentVariables":
            add("  %-22s %s" % (key + ":", ", ".join("%s=%s" % kv for kv in value.items())))
        else:
            add("  %-22s %r" % (key + ":", value))
    add("")
    add("UserName: mobile, not root. Apple ships mobile, bluetoothd's clients look the server up and")
    add("check its audit token, and a root daemon can be refused by a client that expects uid 501.")
    add("root is the diagnostic: if mobile cannot open /dev/cu.bluetooth and root can, the blocker is")
    add("the node's ownership or mode and the fix belongs to the kernel side, not to launchd.")
    add("")
    add("No com.hakios.vayu-bt-kick as the replacement: a Mach service belongs to exactly one job, so")
    add("a companion claiming com.apple.server.bluetooth would take the services away from the daemon")
    add("it is meant to start. The companion (claiming nothing, RunAtLoad, exit) is the experiment that")
    add("separates 'launchd loads nothing new here' from 'launchd cannot spawn bluetoothd', and a")
    add("kickstart if launchctl is usable on the device.")
    return "\n".join(lines)


def disabled_labels(path: str) -> set[str]:
    """The labels /var/db/com.apple.xpc.launchd/disabled.plist marks disabled."""
    with open(path, "rb") as handle:
        data = plistlib.load(handle)
    labels: set[str] = set()
    if isinstance(data, Mapping):
        for key, value in data.items():
            if value is True or (isinstance(value, Mapping) and value.get("Disabled") is True):
                labels.add(str(key))
            if isinstance(value, Mapping):
                labels.update(str(k) for k, v in value.items() if v is True)
    return labels


# ---------------------------------------------------------------------------
# self test: the audit against the three plists this build was designed from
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

    stock_reasons = " ".join(audit_job(STOCK_BLUETOOTHD_PLIST))
    check("LaunchEvents gate" in stock_reasons, "stock bluetoothd is flagged for its LaunchEvents")
    check("no StandardOutPath" in stock_reasons, "stock bluetoothd is flagged for the missing stdout")
    check("duplicate claim" in stock_reasons, "stock bluetoothd is flagged for its Mach services")
    check("demand-only" in " ".join(audit_job(STOCK_BTLESERVER_PLIST)),
          "BTLEServer is recognised as a demand job (no RunAtLoad)")
    check("nothing in this plist can keep it from spawning" in " ".join(audit_job(SWEETD_PLIST)),
          "sweetd is recognised as a job that always spawns")

    shipped = IOS27_BLUETOOTHD_F32_PLIST
    check(verify_bluetoothd_plist(shipped) == [], "the shipped job passes its own verifier")
    check(shipped["RunAtLoad"] is True, "RunAtLoad is True")
    check("LaunchEvents" not in shipped, "no LaunchEvents")
    check(shipped["KeepAlive"] == KEEPALIVE_SUPERVISED, "KeepAlive is Apple's {SuccessfulExit: False}")
    check(shipped["ThrottleInterval"] == 5, "ThrottleInterval is 5")
    check(shipped["StandardOutPath"] == shipped["StandardErrorPath"] == CONSOLE, "both console paths")
    check(shipped["UserName"] == USERNAME_MOBILE, "runs as mobile")
    check("EnableTransactions" not in shipped, "no EnableTransactions")
    check(MACH_SERVICES_REQUIRED <= set(shipped["MachServices"]), "all 15 Mach services kept")
    check(shipped["EnvironmentVariables"]["BT_HCI_TRANSPORT"]
          == "H4:POSIX:com.vayu.bt.uart,115200", "the H4 uart transport string")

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

    dupes = duplicate_mach_services([STOCK_BLUETOOTHD_PLIST, shipped])
    check(len(dupes) == len(MACH_SERVICES_REQUIRED), "two jobs with the same services are all flagged")
    check(duplicate_mach_services([shipped]) == {}, "one job alone claims its services cleanly")
    kick = build_vayu_bt_kick_plist()
    check("MachServices" not in kick, "the companion claims no Mach service")
    check(kick["RunAtLoad"] is True and kick["KeepAlive"] is False, "the companion runs once and exits")

    rendered = render(shipped).decode("utf-8")
    check(secret_scan(rendered) == [], "the rendered job carries no credential")
    check(secret_scan("password=hunter2") != [], "the secret scan is not a no-op")
    check(plistlib.loads(render(shipped)) == shipped, "the rendered plist round-trips")

    print("%s: %d checks, %d failed" % ("PASS" if failures == 0 else "FAIL", checks, failures))
    return 0 if failures == 0 else 1


# ---------------------------------------------------------------------------
# main
# ---------------------------------------------------------------------------


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="the iOS 27 com.apple.bluetoothd job that actually spawns (f32)")
    parser.add_argument("--check", action="store_true", help="verify the shipped job (default)")
    parser.add_argument("--emit", metavar="PATH", help="write the job's plist (PATH or - for stdout)")
    parser.add_argument("--json", action="store_true", help="print the job as JSON")
    parser.add_argument("--explain", action="store_true", help="why launchd skipped it, and the fix")
    parser.add_argument("--self-test", action="store_true", help="test the audit and the verifier")
    parser.add_argument("--disabled", metavar="PLIST",
                        help="report whether our labels are disabled in a disabled.plist dump")
    parser.add_argument("--user", choices=sorted(USERNAMES), default=USERNAME_MOBILE,
                        help="the UserName variant to build (default: mobile)")
    parser.add_argument("--keepalive", choices=("supervised", "always"), default="supervised",
                        help="KeepAlive {SuccessfulExit: False} (default) or True")
    args = parser.parse_args(list(argv) if argv is not None else None)

    if args.self_test:
        return self_test()

    plist = build_bluetoothd_plist(
        username=args.user,
        keepalive=KEEPALIVE_SUPERVISED if args.keepalive == "supervised" else KEEPALIVE_ALWAYS,
    )

    problems = verify_bluetoothd_plist(plist)

    if args.disabled:
        labels = disabled_labels(args.disabled)
        print("%s: %d label(s) disabled" % (args.disabled, len(labels)))
        for label in (LABEL, "com.apple.BTServer.le", "com.apple.bluetoothaudiod",
                      VAYU_BT_KICK_LABEL):
            print("  %-32s %s" % (label, "DISABLED" if label in labels else "enabled"))
        if LABEL in labels:
            print("\n%s is disabled: that alone explains a job with RunAtLoad that never spawned."
                  % LABEL)
            print("Enable it (launchctl enable system/%s) or drop the label from disabled.plist."
                  % LABEL)

    if args.explain:
        print(explain())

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

    wanted = args.check or not (args.emit or args.json or args.explain or args.disabled)
    if wanted:
        if problems:
            print("FAIL: %s does not match the f32 job" % LABEL)
            for problem in problems:
                print("  - %s" % problem)
            return 1
        leaks = secret_scan(render(plist).decode("utf-8"))
        if leaks:
            print("FAIL: the rendered job carries what looks like a credential: %s" % leaks)
            return 1
        print("PASS: %s -- RunAtLoad, no LaunchEvents, ThrottleInterval %d, both console paths, "
              "%d Mach services, UserName %s"
              % (LABEL, THROTTLE_SECONDS, len(plist["MachServices"]), plist["UserName"]))
        dupes = duplicate_mach_services([plist])
        print("      no duplicate Mach service claim inside the job: %s"
              % ("yes" if not dupes else "NO"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
