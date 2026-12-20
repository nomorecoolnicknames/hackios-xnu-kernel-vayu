#!/usr/bin/env python3
"""f38 (n05) — Cellular, Voice Calls, Personal Hotspot, LTE & SMS fixes for iOS 16.5 (vayu).

All changes are strictly opt-in behind default-off (=0) boot-args:
  Umbrella: vayu_f38=1 (enables the 4 flags below unless individually overridden to =0)
  Individual flags (default 0):
    - vayu_calls_fix=1    : apphangd.m runtime NSXPCInterface discovery + TUCallStatus probe +
                            NSSecureCoding class fix; vayu_audio.c immediate q6voice teardown on
                            hangup during ringing/dialing (fixes 30 s retry stall)
    - vayu_hotspot_fix=1  : ctshimd.m CTTetheringStatus userAuthenticated=1 / failure=0, pdp_ip0
                            IPv4 readiness + delegate push on pdp_ip0 up, CT_DATA_CONNECTION_ACTIVATING
                            while asserted, initial tethering push on registration, misPdpMaxHosts=5;
                            vayu_wifi.c + vayu_wifi_ap.c default vayu_wifi_ap=1; init.c default vayu_hotspot=1
    - vayu_lte_fix=1      : vayu_cell_data.c clean WDA DL agg=0 (1 x 2048) + benign 0x3f note;
                            vayu_cell_net.c RX MRU >= 1500 (fixes 1411..1500 B TLS/TCP drops) +
                            unconditional default-route reassert after Wi-Fi takeover;
                            net_test.m sig ordering, en0 !hasIp failover, Global/DNS watch
    - vayu_sms_fix=1      : vayu_sms.c skip 20-slot Raw Read storm on QMI error 47 + 5 s early retry +
                            quiet-refresh 0-msg spam suppression + tag 0 fallback;
                            ctshimd.m getSmsReadyState / getSmscAddress replies + safe legacy SMS logging;
                            bsd/kern/kern_minimac.c check/enable vayu_blastdoor=1 under vayu_f38=1

Idempotent: safe to run multiple times on the same tree.
Usage:
  python3 apply_n05_cell_calls_hotspot.py [--tree /path/to/xnu] [--ul /path/to/userland/src]
"""
import argparse
import os
import sys

DEFAULT_TREE = "/mnt/rb3/hakios-spill/i16-f12/tree"
DEFAULT_UL = "/mnt/rb3/hakios-spill/i16-f12/ul/userland/src"


def patch_file(base, rel, edits, optional=False):
    path = os.path.join(base, rel)
    if not os.path.exists(path):
        if optional:
            print(f"  [SKIP] {rel} (not present at {path})")
            return
        raise FileNotFoundError(f"Required target file missing: {path}")

    src = open(path, "r").read()
    orig_braces = src.count("{") - src.count("}")
    applied = 0
    skipped = 0

    for tag, marker, old, new in edits:
        if marker in src:
            skipped += 1
            continue
        cnt = src.count(old)
        if cnt != 1:
            raise AssertionError(f"{rel} [{tag}]: expected 1 match, got {cnt}")
        src = src.replace(old, new, 1)
        applied += 1

    new_braces = src.count("{") - src.count("}")
    if new_braces != orig_braces:
        raise AssertionError(
            f"{rel}: brace balance changed ({orig_braces} -> {new_braces})"
        )

    if applied > 0:
        open(path, "w").write(src)
    print(f"  [OK] {rel}: {applied} applied, {skipped} already present")


def apply_all(tree_dir, ul_dir):
    # =========================================================================
    # 1. CALLS: apphangd.m (runtime NSXPCInterface scan + NSSecureCoding fix +
    #    runtime TUCallStatus probe + call selector audit)
    # =========================================================================
    patch_file(ul_dir, "apphangd.m", [
        ("include_sysctl",
         "#include <sys/sysctl.h>",
         "#include <sys/ioctl.h>\n#include <unistd.h>",
         "#include <sys/ioctl.h>\n#include <sys/sysctl.h>\n#include <unistd.h>"),

        ("calls_fix_bootarg",
         "apphang_calls_fix_enabled(void)",
         "static void\napphanglog(const char *fmt, ...)",
         "/* f38: opt-in gate (vayu_calls_fix=1 or vayu_f38=1 unless vayu_calls_fix=0). */\n"
         "static BOOL\n"
         "apphang_calls_fix_enabled(void)\n"
         "{\n"
         "\tstatic int cached = -1;\n"
         "\tif (cached < 0) {\n"
         "\t\tchar args[4096];\n"
         "\t\tsize_t size = sizeof(args) - 1;\n"
         "\t\tmemset(args, 0, sizeof(args));\n"
         "\t\tif (sysctlbyname(\"kern.bootargs\", args, &size, NULL, 0) == 0) {\n"
         "\t\t\targs[size < sizeof(args) ? size : sizeof(args) - 1] = 0;\n"
         "\t\t\tif (strstr(args, \"vayu_calls_fix=0\") != NULL) {\n"
         "\t\t\t\tcached = 0;\n"
         "\t\t\t} else if (strstr(args, \"vayu_calls_fix=1\") != NULL ||\n"
         "\t\t\t    strstr(args, \"vayu_f38=1\") != NULL) {\n"
         "\t\t\t\tcached = 1;\n"
         "\t\t\t} else {\n"
         "\t\t\t\tcached = 0;\n"
         "\t\t\t}\n"
         "\t\t} else {\n"
         "\t\t\tcached = 0;\n"
         "\t\t}\n"
         "\t}\n"
         "\treturn cached != 0;\n"
         "}\n\n"
         "static void\napphanglog(const char *fmt, ...)"),

        ("telephony_classes_secure_coding",
         "/* f38: NSSecureCoding-only class set",
         "\tNSMutableSet *classes = [NSMutableSet setWithObjects:\n"
         "\t    [NSObject class], [NSString class], [NSArray class], [NSDictionary class],\n"
         "\t    [NSSet class], [NSNumber class], [NSData class], [NSDate class],\n"
         "\t    [NSUUID class], [NSError class], [NSXPCListenerEndpoint class], [NSURL class], [NSNull class], nil];\n"
         "\tcount = objc_getClassList(NULL, 0);\n"
         "\tif (count > 0) {\n"
         "\t\tClass *list = calloc((size_t)count, sizeof(Class));\n"
         "\t\tif (list != NULL) {\n"
         "\t\t\tcount = objc_getClassList(list, count);\n"
         "\t\t\tfor (i = 0; i < count; i++) {\n"
         "\t\t\t\tconst char *name = class_getName(list[i]);\n"
         "\t\t\t\t/* NSXPC's setClasses: accepts only NSSecureCoding classes; a\n"
         "\t\t\t\t * non-conforming class in the set makes the whole call throw and\n"
         "\t\t\t\t * leaves the client without the reply classes it needs. */\n"
         "\t\t\t\tif (name != NULL && strncmp(name, \"TU\", 2) == 0 &&\n"
         "\t\t\t\t    [list[i] conformsToProtocol:@protocol(NSSecureCoding)]) {\n"
         "\t\t\t\t\t[classes addObject:list[i]];\n"
         "\t\t\t\t}\n"
         "\t\t\t}\n"
         "\t\t\tfree(list);\n"
         "\t\t}\n"
         "\t}",
         "\t/* f38: NSSecureCoding-only class set — never put NSObject (not NSSecureCoding,\n"
         "\t * which causes setClasses:forSelector:argumentIndex:ofReply: to throw). */\n"
         "\tNSMutableSet *classes = [NSMutableSet setWithObjects:\n"
         "\t    [NSString class], [NSArray class], [NSDictionary class],\n"
         "\t    [NSSet class], [NSNumber class], [NSData class], [NSDate class],\n"
         "\t    [NSUUID class], [NSError class], [NSXPCListenerEndpoint class], [NSURL class], [NSNull class], nil];\n"
         "\tif (!apphang_calls_fix_enabled()) {\n"
         "\t\t[classes addObject:[NSObject class]];\n"
         "\t} else {\n"
         "\t\tconst char *extra_foundation[] = {\n"
         "\t\t\t\"NSOrderedSet\", \"NSIndexSet\", \"NSValue\", \"NSLocale\",\n"
         "\t\t\t\"NSPersonNameComponents\", \"NSDateComponents\", \"NSAttributedString\",\n"
         "\t\t};\n"
         "\t\tfor (unsigned e = 0; e < sizeof(extra_foundation) / sizeof(extra_foundation[0]); e++) {\n"
         "\t\t\tClass fc = NSClassFromString([NSString stringWithUTF8String:extra_foundation[e]]);\n"
         "\t\t\tif (fc != Nil && [fc conformsToProtocol:@protocol(NSSecureCoding)]) {\n"
         "\t\t\t\t[classes addObject:fc];\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t}\n"
         "\tcount = objc_getClassList(NULL, 0);\n"
         "\tif (count > 0) {\n"
         "\t\tClass *list = calloc((size_t)count, sizeof(Class));\n"
         "\t\tif (list != NULL) {\n"
         "\t\t\tcount = objc_getClassList(list, count);\n"
         "\t\t\tfor (i = 0; i < count; i++) {\n"
         "\t\t\t\tconst char *name = class_getName(list[i]);\n"
         "\t\t\t\tBOOL match = (name != NULL && strncmp(name, \"TU\", 2) == 0);\n"
         "\t\t\t\tif (!match && apphang_calls_fix_enabled() && name != NULL) {\n"
         "\t\t\t\t\tmatch = (strncmp(name, \"CX\", 2) == 0 || strncmp(name, \"CN\", 2) == 0);\n"
         "\t\t\t\t}\n"
         "\t\t\t\tif (match && [list[i] conformsToProtocol:@protocol(NSSecureCoding)]) {\n"
         "\t\t\t\t\t[classes addObject:list[i]];\n"
         "\t\t\t\t}\n"
         "\t\t\t}\n"
         "\t\t\tfree(list);\n"
         "\t\t}\n"
         "\t}"),

        ("runtime_xpc_interface_discovery",
         "apple_tu_discover_interfaces(void)",
         "static NSXPCInterface *\n"
         "apple_tu_xpc_interface(NSString *selectorName, NSString **usedSource)",
         "/*\n"
         " * f38 (vayu_calls_fix=1): Universal runtime discovery of Apple's TelephonyUtilities\n"
         " * NSXPCInterface builders via objc_getClassList + class_copyMethodList(metaclass).\n"
         " * Scans NSXPCInterface (categories added by TelephonyUtilities) and every class in\n"
         " * TelephonyUtilities (TU* or image path containing \"TelephonyUtilities\"), indexing\n"
         " * discovered 0-arg +*Interface class methods by protocol_getName(iface.protocol).\n"
         " * Populated once in main() before listeners start; read-only on XPC queues.\n"
         " */\n"
         "struct tu_discovered_iface {\n"
         "\tClass cls;\n"
         "\tSEL sel;\n"
         "\tProtocol *proto;\n"
         "\tchar proto_name[128];\n"
         "\tchar source[192];\n"
         "};\n\n"
         "#define TU_DISCOVERED_MAX 64\n"
         "static struct tu_discovered_iface g_tu_ifaces[TU_DISCOVERED_MAX];\n"
         "static unsigned g_tu_iface_count = 0;\n\n"
         "static BOOL\n"
         "tu_selector_looks_like_xpc_interface(const char *sel_name)\n"
         "{\n"
         "\tif (sel_name == NULL || strchr(sel_name, ':') != NULL) {\n"
         "\t\treturn NO;\n"
         "\t}\n"
         "\tif (strstr(sel_name, \"XPCInterface\") != NULL) {\n"
         "\t\treturn YES;\n"
         "\t}\n"
         "\tif (strstr(sel_name, \"Interface\") != NULL &&\n"
         "\t    (strstr(sel_name, \"callServices\") != NULL || strstr(sel_name, \"CallServices\") != NULL ||\n"
         "\t     strstr(sel_name, \"Daemon\") != NULL || strstr(sel_name, \"Server\") != NULL ||\n"
         "\t     strstr(sel_name, \"Client\") != NULL || strstr(sel_name, \"Conduit\") != NULL ||\n"
         "\t     strstr(sel_name, \"CallCenter\") != NULL)) {\n"
         "\t\treturn YES;\n"
         "\t}\n"
         "\treturn NO;\n"
         "}\n\n"
         "static void\n"
         "apple_tu_discover_interfaces(void)\n"
         "{\n"
         "\tint count;\n"
         "\tClass *list;\n"
         "\tClass xpc_cls = [NSXPCInterface class];\n\n"
         "\tif (!apphang_calls_fix_enabled()) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tg_tu_iface_count = 0;\n"
         "\tcount = objc_getClassList(NULL, 0);\n"
         "\tif (count <= 0) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tlist = calloc((size_t)count, sizeof(Class));\n"
         "\tif (list == NULL) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tcount = objc_getClassList(list, count);\n"
         "\tfor (int i = 0; i < count && g_tu_iface_count < TU_DISCOVERED_MAX; i++) {\n"
         "\t\tClass cls = list[i];\n"
         "\t\tconst char *cname = class_getName(cls);\n"
         "\t\tconst char *img = class_getImageName(cls);\n"
         "\t\tBOOL candidate = (cls == xpc_cls) ||\n"
         "\t\t    (cname != NULL && strncmp(cname, \"TU\", 2) == 0) ||\n"
         "\t\t    (img != NULL && strstr(img, \"TelephonyUtilities\") != NULL);\n"
         "\t\tif (!candidate) {\n"
         "\t\t\tcontinue;\n"
         "\t\t}\n"
         "\t\tClass meta = object_getClass((id)cls);\n"
         "\t\tif (meta == Nil) {\n"
         "\t\t\tcontinue;\n"
         "\t\t}\n"
         "\t\tunsigned int mcount = 0;\n"
         "\t\tMethod *methods = class_copyMethodList(meta, &mcount);\n"
         "\t\tfor (unsigned int m = 0; m < mcount && g_tu_iface_count < TU_DISCOVERED_MAX; m++) {\n"
         "\t\t\tSEL sel = method_getName(methods[m]);\n"
         "\t\t\tconst char *sname = sel != NULL ? sel_getName(sel) : NULL;\n"
         "\t\t\tconst char *enc = method_getTypeEncoding(methods[m]);\n"
         "\t\t\tif (!tu_selector_looks_like_xpc_interface(sname)) {\n"
         "\t\t\t\tcontinue;\n"
         "\t\t\t}\n"
         "\t\t\tif (method_getNumberOfArguments(methods[m]) != 2 || enc == NULL || enc[0] != '@') {\n"
         "\t\t\t\tcontinue;\n"
         "\t\t\t}\n"
         "\t\t\t@try {\n"
         "\t\t\t\tid obj = ((id (*)(id, SEL))objc_msgSend)(cls, sel);\n"
         "\t\t\t\tif (obj != nil && [obj isKindOfClass:xpc_cls]) {\n"
         "\t\t\t\t\tNSXPCInterface *iface = (NSXPCInterface *)obj;\n"
         "\t\t\t\t\tProtocol *p = iface.protocol;\n"
         "\t\t\t\t\tif (p != nil) {\n"
         "\t\t\t\t\t\tconst char *pname = protocol_getName(p);\n"
         "\t\t\t\t\t\tstruct tu_discovered_iface *slot = &g_tu_ifaces[g_tu_iface_count++];\n"
         "\t\t\t\t\t\tslot->cls = cls;\n"
         "\t\t\t\t\t\tslot->sel = sel;\n"
         "\t\t\t\t\t\tslot->proto = p;\n"
         "\t\t\t\t\t\tsnprintf(slot->proto_name, sizeof(slot->proto_name), \"%s\",\n"
         "\t\t\t\t\t\t    pname != NULL ? pname : \"?\");\n"
         "\t\t\t\t\t\tsnprintf(slot->source, sizeof(slot->source), \"+[%s %s]\",\n"
         "\t\t\t\t\t\t    cname != NULL ? cname : \"?\", sname);\n"
         "\t\t\t\t\t\tapphanglog(\"apple-iface-scan: %s -> %s\", slot->source, slot->proto_name);\n"
         "\t\t\t\t\t\tif (strstr(slot->proto_name, \"Server\") != NULL ||\n"
         "\t\t\t\t\t\t    strstr(slot->proto_name, \"Daemon\") != NULL) {\n"
         "\t\t\t\t\t\t\tadd_protocol_methods(p);\n"
         "\t\t\t\t\t\t}\n"
         "\t\t\t\t\t}\n"
         "\t\t\t\t}\n"
         "\t\t\t} @catch (NSException *e) {\n"
         "\t\t\t\tapphanglog(\"apple-iface-scan: +[%s %s] threw %s: %s\",\n"
         "\t\t\t\t    cname ? cname : \"?\", sname, e.name.UTF8String, e.reason.UTF8String);\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t\tfree(methods);\n"
         "\t}\n"
         "\tfree(list);\n"
         "\tapphanglog(\"apple-iface-scan: discovered %u native TelephonyUtilities NSXPCInterface(s)\",\n"
         "\t    g_tu_iface_count);\n"
         "}\n\n"
         "static NSXPCInterface *\n"
         "apple_tu_xpc_interface_for_protocol(NSString *protocolName, NSString *fallbackProtocol, NSString **usedSource)\n"
         "{\n"
         "\tif (!apphang_calls_fix_enabled() || protocolName == nil || g_tu_iface_count == 0) {\n"
         "\t\treturn nil;\n"
         "\t}\n"
         "\tconst char *want = protocolName.UTF8String;\n"
         "\tconst char *fb = fallbackProtocol != nil ? fallbackProtocol.UTF8String : NULL;\n"
         "\t/* Pass 1: exact protocol name match. */\n"
         "\tfor (unsigned i = 0; i < g_tu_iface_count; i++) {\n"
         "\t\tif (strcmp(g_tu_ifaces[i].proto_name, want) == 0) {\n"
         "\t\t\t@try {\n"
         "\t\t\t\tid obj = ((id (*)(id, SEL))objc_msgSend)(g_tu_ifaces[i].cls, g_tu_ifaces[i].sel);\n"
         "\t\t\t\tif (obj != nil && [obj isKindOfClass:[NSXPCInterface class]]) {\n"
         "\t\t\t\t\tif (usedSource != NULL) {\n"
         "\t\t\t\t\t\t*usedSource = [NSString stringWithUTF8String:g_tu_ifaces[i].source];\n"
         "\t\t\t\t\t}\n"
         "\t\t\t\t\treturn (NSXPCInterface *)obj;\n"
         "\t\t\t\t}\n"
         "\t\t\t} @catch (__unused NSException *e) {\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t}\n"
         "\t/* Pass 2: fallback protocol name or protocol conformance (e.g. TUCallServicesXPCServer adopts TUCallCenterXPCServer). */\n"
         "\tProtocol *want_p = NSProtocolFromString(protocolName);\n"
         "\tProtocol *fb_p = fallbackProtocol != nil ? NSProtocolFromString(fallbackProtocol) : nil;\n"
         "\tfor (unsigned i = 0; i < g_tu_iface_count; i++) {\n"
         "\t\tBOOL ok = (fb != NULL && strcmp(g_tu_ifaces[i].proto_name, fb) == 0) ||\n"
         "\t\t    (want_p != nil && protocol_conformsToProtocol(g_tu_ifaces[i].proto, want_p)) ||\n"
         "\t\t    (fb_p != nil && protocol_conformsToProtocol(g_tu_ifaces[i].proto, fb_p));\n"
         "\t\tif (ok) {\n"
         "\t\t\t@try {\n"
         "\t\t\t\tid obj = ((id (*)(id, SEL))objc_msgSend)(g_tu_ifaces[i].cls, g_tu_ifaces[i].sel);\n"
         "\t\t\t\tif (obj != nil && [obj isKindOfClass:[NSXPCInterface class]]) {\n"
         "\t\t\t\t\tif (usedSource != NULL) {\n"
         "\t\t\t\t\t\t*usedSource = [NSString stringWithUTF8String:g_tu_ifaces[i].source];\n"
         "\t\t\t\t\t}\n"
         "\t\t\t\t\treturn (NSXPCInterface *)obj;\n"
         "\t\t\t\t}\n"
         "\t\t\t} @catch (__unused NSException *e) {\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t}\n"
         "\treturn nil;\n"
         "}\n\n"
         "static NSXPCInterface *\n"
         "apple_tu_xpc_interface(NSString *selectorName, NSString **usedSource)"),

        ("runtime_call_status_probe",
         "tu_status_probe_runtime(void)",
         "/* TUCallStatus, from TUCall.h: the order the class decodes (\"callStatus\" is the\n"
         " * int key -[TUProxyCall initWithCoder:] reads, re_calls_xpc_exact.txt:1037). */\n"
         "#define TU_CALL_STATUS_DIALING          1\n"
         "#define TU_CALL_STATUS_SENDING          2\n"
         "#define TU_CALL_STATUS_RINGING          3\n"
         "#define TU_CALL_STATUS_INCOMING         4\n"
         "#define TU_CALL_STATUS_ACTIVE           5\n"
         "#define TU_CALL_STATUS_HELD             6\n"
         "#define TU_CALL_STATUS_DISCONNECTING    7\n"
         "#define TU_CALL_STATUS_DISCONNECTED     8",
         "/* TUCallStatus: legacy fallback constants (when vayu_calls_fix=0) and runtime-probed\n"
         " * iOS 16.5 TelephonyUtilities values (when vayu_calls_fix=1: Active=1, Held=2,\n"
         " * Sending/Dialing=3, Awaiting/Incoming=4, Disconnecting=5, Disconnected=6). */\n"
         "static int g_tu_st_active        = 5;\n"
         "static int g_tu_st_held          = 6;\n"
         "static int g_tu_st_dialing       = 1;\n"
         "static int g_tu_st_sending       = 2;\n"
         "static int g_tu_st_ringing       = 3;\n"
         "static int g_tu_st_incoming      = 4;\n"
         "static int g_tu_st_disconnecting = 7;\n"
         "static int g_tu_st_disconnected  = 8;\n\n"
         "#define TU_CALL_STATUS_DIALING          g_tu_st_dialing\n"
         "#define TU_CALL_STATUS_SENDING          g_tu_st_sending\n"
         "#define TU_CALL_STATUS_RINGING          g_tu_st_ringing\n"
         "#define TU_CALL_STATUS_INCOMING         g_tu_st_incoming\n"
         "#define TU_CALL_STATUS_ACTIVE           g_tu_st_active\n"
         "#define TU_CALL_STATUS_HELD             g_tu_st_held\n"
         "#define TU_CALL_STATUS_DISCONNECTING    g_tu_st_disconnecting\n"
         "#define TU_CALL_STATUS_DISCONNECTED     g_tu_st_disconnected\n\n"
         "static void\n"
         "tu_status_probe_runtime(void)\n"
         "{\n"
         "\tif (!apphang_calls_fix_enabled()) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\t/* Standard Apple TelephonyUtilities / CTCallStatus enum values. */\n"
         "\tg_tu_st_active        = 1;\n"
         "\tg_tu_st_held          = 2;\n"
         "\tg_tu_st_dialing       = 3;\n"
         "\tg_tu_st_sending       = 3;\n"
         "\tg_tu_st_ringing       = 4;\n"
         "\tg_tu_st_incoming      = 4;\n"
         "\tg_tu_st_disconnecting = 5;\n"
         "\tg_tu_st_disconnected  = 6;\n"
         "\t/* Self-verify against TUStringForCallStatus() in the loaded framework if exported. */\n"
         "\ttypedef id (*tu_str_fn)(int);\n"
         "\ttu_str_fn fn = (tu_str_fn)dlsym(RTLD_DEFAULT, \"TUStringForCallStatus\");\n"
         "\tif (fn != NULL) {\n"
         "\t\tfor (int s = 1; s <= 8; s++) {\n"
         "\t\t\t@try {\n"
         "\t\t\t\tid str = fn(s);\n"
         "\t\t\t\tif ([str isKindOfClass:[NSString class]]) {\n"
         "\t\t\t\t\tNSString *low = [(NSString *)str lowercaseString];\n"
         "\t\t\t\t\tif ([low rangeOfString:@\"active\"].location != NSNotFound) g_tu_st_active = s;\n"
         "\t\t\t\t\telse if ([low rangeOfString:@\"held\"].location != NSNotFound) g_tu_st_held = s;\n"
         "\t\t\t\t\telse if ([low rangeOfString:@\"sending\"].location != NSNotFound ||\n"
         "\t\t\t\t\t         [low rangeOfString:@\"dialing\"].location != NSNotFound) {\n"
         "\t\t\t\t\t\tg_tu_st_dialing = s; g_tu_st_sending = s;\n"
         "\t\t\t\t\t} else if ([low rangeOfString:@\"awaiting\"].location != NSNotFound ||\n"
         "\t\t\t\t\t           [low rangeOfString:@\"incoming\"].location != NSNotFound ||\n"
         "\t\t\t\t\t           [low rangeOfString:@\"ringing\"].location != NSNotFound) {\n"
         "\t\t\t\t\t\tg_tu_st_ringing = s; g_tu_st_incoming = s;\n"
         "\t\t\t\t\t} else if ([low rangeOfString:@\"disconnecting\"].location != NSNotFound) g_tu_st_disconnecting = s;\n"
         "\t\t\t\t\telse if ([low rangeOfString:@\"disconnected\"].location != NSNotFound) g_tu_st_disconnected = s;\n"
         "\t\t\t\t}\n"
         "\t\t\t} @catch (__unused NSException *e) {\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t}\n"
         "\tapphanglog(\"calls: TUCallStatus map (%s): active=%d held=%d sending=%d incoming=%d disconnecting=%d disconnected=%d\",\n"
         "\t    fn != NULL ? \"TUStringForCallStatus\" : \"Apple TUCall.h\",\n"
         "\t    g_tu_st_active, g_tu_st_held, g_tu_st_sending, g_tu_st_incoming,\n"
         "\t    g_tu_st_disconnecting, g_tu_st_disconnected);\n"
         "}"),

        ("tu_status_name_if_else",
         "/* f38: dynamic TUCallStatus names */",
         "static NSString *\n"
         "tu_status_name(int status)\n"
         "{\n"
         "\tswitch (status) {\n"
         "\tcase TU_CALL_STATUS_DIALING: return @\"dialing\";\n"
         "\tcase TU_CALL_STATUS_SENDING: return @\"sending\";\n"
         "\tcase TU_CALL_STATUS_RINGING: return @\"ringing\";\n"
         "\tcase TU_CALL_STATUS_INCOMING: return @\"incoming\";\n"
         "\tcase TU_CALL_STATUS_ACTIVE: return @\"active\";\n"
         "\tcase TU_CALL_STATUS_HELD: return @\"held\";\n"
         "\tcase TU_CALL_STATUS_DISCONNECTING: return @\"disconnecting\";\n"
         "\tcase TU_CALL_STATUS_DISCONNECTED: return @\"disconnected\";\n"
         "\tdefault: return @\"unknown\";\n"
         "\t}\n"
         "}",
         "static NSString *\n"
         "tu_status_name(int status)\n"
         "{\n"
         "\t/* f38: dynamic TUCallStatus names */\n"
         "\tif (status == TU_CALL_STATUS_ACTIVE) return @\"active\";\n"
         "\tif (status == TU_CALL_STATUS_HELD) return @\"held\";\n"
         "\tif (status == TU_CALL_STATUS_DIALING) return @\"dialing\";\n"
         "\tif (status == TU_CALL_STATUS_SENDING) return @\"sending\";\n"
         "\tif (status == TU_CALL_STATUS_INCOMING) return @\"incoming\";\n"
         "\tif (status == TU_CALL_STATUS_RINGING) return @\"ringing\";\n"
         "\tif (status == TU_CALL_STATUS_DISCONNECTING) return @\"disconnecting\";\n"
         "\tif (status == TU_CALL_STATUS_DISCONNECTED) return @\"disconnected\";\n"
         "\treturn @\"unknown\";\n"
         "}"),

        ("listener_use_discovered_interfaces",
         "apple_tu_xpc_interface_for_protocol(protocol_name",
         "\t\tNSString *srv_src = nil;\n"
         "\t\tNSXPCInterface *apple_srv = apple_tu_xpc_interface(server_iface_sel, &srv_src);\n"
         "\t\tif (apple_srv != nil && apple_srv.protocol != nil) {\n"
         "\t\t\tproto = apple_srv.protocol;\n"
         "\t\t}",
         "\t\tNSString *srv_src = nil;\n"
         "\t\tNSXPCInterface *apple_srv = apple_tu_xpc_interface(server_iface_sel, &srv_src);\n"
         "\t\tif (apple_srv == nil && protocol_name != nil) {\n"
         "\t\t\tNSString *fb = [protocol_name isEqualToString:@\"TUCallServicesXPCServer\"] ?\n"
         "\t\t\t    @\"TUCallCenterXPCServer\" : nil;\n"
         "\t\t\tapple_srv = apple_tu_xpc_interface_for_protocol(protocol_name, fb, &srv_src);\n"
         "\t\t}\n"
         "\t\tif (apple_srv != nil && apple_srv.protocol != nil) {\n"
         "\t\t\tproto = apple_srv.protocol;\n"
         "\t\t}"),

        ("listener_use_discovered_client_interface",
         "apple_tu_xpc_interface_for_protocol(cli_proto",
         "\t\t\t\tNSString *apple_cli_src = nil;\n"
         "\t\t\t\tNSXPCInterface *remote = apple_tu_xpc_interface(client_iface_sel, &apple_cli_src);\n\n"
         "\t\t\t\tif (remote != nil) {\n"
         "\t\t\t\t\tconnection.remoteObjectInterface = remote;\n"
         "\t\t\t\t\tcli_src = apple_cli_src;\n"
         "\t\t\t\t} else if (native_calls_enabled()) {",
         "\t\t\t\tNSString *apple_cli_src = nil;\n"
         "\t\t\t\tNSXPCInterface *remote = apple_tu_xpc_interface(client_iface_sel, &apple_cli_src);\n"
         "\t\t\t\tif (remote == nil && apphang_calls_fix_enabled()) {\n"
         "\t\t\t\t\tNSString *cli_proto = nil;\n"
         "\t\t\t\t\tNSString *cli_fb = nil;\n"
         "\t\t\t\t\tif ([self.serviceName rangeOfString:@\"callstatecontroller\"].location != NSNotFound) {\n"
         "\t\t\t\t\t\tcli_proto = @\"TUCallServicesXPCClient\";\n"
         "\t\t\t\t\t\tcli_fb = @\"TUCallCenterXPCClient\";\n"
         "\t\t\t\t\t} else if ([self.serviceName rangeOfString:@\"callprovidermanager\"].location != NSNotFound) {\n"
         "\t\t\t\t\t\tcli_proto = @\"TUCallProviderManagerXPCClient\";\n"
         "\t\t\t\t\t} else if ([self.serviceName rangeOfString:@\"callcapabilities\"].location != NSNotFound) {\n"
         "\t\t\t\t\t\tcli_proto = @\"TUCallCapabilitiesXPCClient\";\n"
         "\t\t\t\t\t} else if ([self.serviceName rangeOfString:@\"neighborhood-activities\"].location != NSNotFound) {\n"
         "\t\t\t\t\t\tcli_proto = @\"TUNeighborhoodActivityConduitXPCClient\";\n"
         "\t\t\t\t\t}\n"
         "\t\t\t\t\tif (cli_proto != nil) {\n"
         "\t\t\t\t\t\tremote = apple_tu_xpc_interface_for_protocol(cli_proto, cli_fb, &apple_cli_src);\n"
         "\t\t\t\t\t}\n"
         "\t\t\t\t}\n\n"
         "\t\t\t\tif (remote != nil) {\n"
         "\t\t\t\t\tconnection.remoteObjectInterface = remote;\n"
         "\t\t\t\t\tcli_src = apple_cli_src;\n"
         "\t\t\t\t} else if (native_calls_enabled()) {"),

        ("main_call_discover_and_probe",
         "apple_tu_discover_interfaces();",
         "\t\t\t\tif (iface != nil && iface.protocol != nil) {\n"
         "\t\t\t\t\tadd_protocol_methods(iface.protocol);\n"
         "\t\t\t\t\tapphanglog(\"apple-iface: %s -> %s\", src.UTF8String,\n"
         "\t\t\t\t\t    protocol_getName(iface.protocol));\n"
         "\t\t\t\t}\n"
         "\t\t\t}\n"
         "\t\t}",
         "\t\t\t\tif (iface != nil && iface.protocol != nil) {\n"
         "\t\t\t\t\tadd_protocol_methods(iface.protocol);\n"
         "\t\t\t\t\tapphanglog(\"apple-iface: %s -> %s\", src.UTF8String,\n"
         "\t\t\t\t\t    protocol_getName(iface.protocol));\n"
         "\t\t\t\t}\n"
         "\t\t\t}\n"
         "\t\t\tapple_tu_discover_interfaces();\n"
         "\t\t\ttu_status_probe_runtime();\n"
         "\t\t}"),

        ("call_selector_route_pick",
         "pickRouteWithUniqueIdentifier",
         "\tBOOL route = [selector rangeOfString:@\"AudioOutput\"].location != NSNotFound ||\n"
         "\t    [selector rangeOfString:@\"AudioRoute\"].location != NSNotFound ||\n"
         "\t    [selector rangeOfString:@\"Speaker\"].location != NSNotFound;",
         "\tBOOL route = [selector rangeOfString:@\"AudioOutput\"].location != NSNotFound ||\n"
         "\t    [selector rangeOfString:@\"AudioRoute\"].location != NSNotFound ||\n"
         "\t    [selector rangeOfString:@\"Speaker\"].location != NSNotFound ||\n"
         "\t    (apphang_calls_fix_enabled() &&\n"
         "\t     [selector hasPrefix:@\"pickRouteWithUniqueIdentifier\"]);"),
    ])

    # =========================================================================
    # 1b. CALLS AUDIO: vayu_audio.c (immediate teardown on hangup during ringing)
    # =========================================================================
    patch_file(tree_dir, "bsd/dev/vayu_audio.c", [
        ("calls_fix_var",
         "static uint32_t call_audio_fast_stop;",
         "static uint32_t call_mic_share;         /* f37 (vayu_call_mic_share=1): pause /dev/hakios-mic during voice calls */",
         "static uint32_t call_mic_share;         /* f37 (vayu_call_mic_share=1): pause /dev/hakios-mic during voice calls */\n"
         "static uint32_t call_audio_fast_stop;   /* f38 (vayu_calls_fix=1): honor hangup immediately during START VOICE retry */"),

        ("calls_fix_parse",
         "vayu_calls_fix=1: immediate q6voice teardown",
         "\t\tPE_parse_boot_argn(\"vayu_call_mic_share\", &call_mic_share, sizeof(call_mic_share));\n"
         "\t\tif (call_mic_share != 0) {\n"
         "\t\t\tsay(\"vayu-audio: vayu_call_mic_share=1: /dev/hakios-mic pauses cleanly during q6voice calls\\n\");\n"
         "\t\t}",
         "\t\tPE_parse_boot_argn(\"vayu_call_mic_share\", &call_mic_share, sizeof(call_mic_share));\n"
         "\t\tif (call_mic_share != 0) {\n"
         "\t\t\tsay(\"vayu-audio: vayu_call_mic_share=1: /dev/hakios-mic pauses cleanly during q6voice calls\\n\");\n"
         "\t\t}\n"
         "\t\t{\n"
         "\t\t\tuint32_t f38 = 0;\n"
         "\t\t\tif (PE_parse_boot_argn(\"vayu_f38\", &f38, sizeof(f38)) && f38 != 0) call_audio_fast_stop = 1;\n"
         "\t\t}\n"
         "\t\tPE_parse_boot_argn(\"vayu_calls_fix\", &call_audio_fast_stop, sizeof(call_audio_fast_stop));\n"
         "\t\tif (call_audio_fast_stop != 0) {\n"
         "\t\t\tsay(\"vayu-audio: vayu_calls_fix=1: immediate q6voice teardown on hangup during ringing/dialing\\n\");\n"
         "\t\t}"),

        ("calls_fix_retry_abort",
         "call_audio_fast_stop != 0 && call_audio_pending == 2",
         "\t\tif (!voice.started && (mode == 2 || mode == 3) && !gave_up_said) {\n"
         "\t\t\tif (voice_start_give_up(&p, call_audio_retry)) {\n"
         "\t\t\t\tvoice_say(\"vayu_call_audio=1: START VOICE was not taken in %u s: the path stays up \"\n"
         "\t\t\t\t    \"without it (the call's state is the modem's)\\n\", call_audio_retry);\n"
         "\t\t\t\tgave_up_said = true;\n"
         "\t\t\t} else {\n"
         "\t\t\t\tdelay_for_interval(2, NSEC_PER_SEC);\n"
         "\t\t\t\tif (voice_start()) {\n"
         "\t\t\t\t\tuint64_t ns;\n"
         "\t\t\t\t\tabsolutetime_to_nanoseconds(mach_absolute_time() - p.began, &ns);\n"
         "\t\t\t\t\tvoice_say(\"vayu_call_audio=1: START VOICE taken on the retry, %llu ms into the call's path\\n\",\n"
         "\t\t\t\t\t    ns / NSEC_PER_MSEC);\n"
         "\t\t\t\t}\n"
         "\t\t\t\tcontinue;\n"
         "\t\t\t}\n"
         "\t\t}",
         "\t\tif (!(call_audio_fast_stop != 0 && call_audio_pending == 2) &&\n"
         "\t\t    !voice.started && (mode == 2 || mode == 3) && !gave_up_said) {\n"
         "\t\t\tif (voice_start_give_up(&p, call_audio_retry)) {\n"
         "\t\t\t\tvoice_say(\"vayu_call_audio=1: START VOICE was not taken in %u s: the path stays up \"\n"
         "\t\t\t\t    \"without it (the call's state is the modem's)\\n\", call_audio_retry);\n"
         "\t\t\t\tgave_up_said = true;\n"
         "\t\t\t} else {\n"
         "\t\t\t\tif (call_audio_fast_stop != 0) {\n"
         "\t\t\t\t\tfor (unsigned w = 0; w < 20 && call_audio_pending != 2; w++) {\n"
         "\t\t\t\t\t\tdelay_for_interval(100, NSEC_PER_MSEC);\n"
         "\t\t\t\t\t}\n"
         "\t\t\t\t} else {\n"
         "\t\t\t\t\tdelay_for_interval(2, NSEC_PER_SEC);\n"
         "\t\t\t\t}\n"
         "\t\t\t\tif (!(call_audio_fast_stop != 0 && call_audio_pending == 2)) {\n"
         "\t\t\t\t\tif (voice_start()) {\n"
         "\t\t\t\t\t\tuint64_t ns;\n"
         "\t\t\t\t\t\tabsolutetime_to_nanoseconds(mach_absolute_time() - p.began, &ns);\n"
         "\t\t\t\t\t\tvoice_say(\"vayu_call_audio=1: START VOICE taken on the retry, %llu ms into the call's path\\n\",\n"
         "\t\t\t\t\t\t    ns / NSEC_PER_MSEC);\n"
         "\t\t\t\t\t}\n"
         "\t\t\t\t\tcontinue;\n"
         "\t\t\t\t}\n"
         "\t\t\t}\n"
         "\t\t}"),
    ])

    # =========================================================================
    # 2. PERSONAL HOTSPOT + 4b. SMS: ctshimd.m
    # =========================================================================
    patch_file(ul_dir, "ctshimd.m", [
        ("hotspot_sms_flags",
         "static int g_hotspot_fix = 0;",
         "static int g_ct_tether_hosts = 1;       /* ct_tether_hosts=N: misPdpMaxHosts, one tethered host by default */",
         "static int g_ct_tether_hosts = 1;       /* ct_tether_hosts=N: misPdpMaxHosts, one tethered host by default */\n"
         "static int g_hotspot_fix = 0;           /* f38 (vayu_hotspot_fix=1): userAuthenticated=1, pdp_ip0 IPv4 check & delegate notify */\n"
         "static int g_sms_fix = 0;               /* f38 (vayu_sms_fix=1): getSmsReadyState / getSmscAddress replies */"),

        ("tether_pdp_if_ready",
         "tether_pdp_if_ready(void)",
         "static int\n"
         "tether_data_call_up(void)\n"
         "{\n"
         "\treturn ct_sysctl_int(\"kern.vayu.cellular_data\", 0) != 0;\n"
         "}",
         "/* f38: check if pdp_ip0 is UP|RUNNING with a real IPv4 address (not merely attached link-down). */\n"
         "static int\n"
         "tether_pdp_if_ready(void)\n"
         "{\n"
         "\tstruct ifaddrs *ifa = NULL, *p;\n"
         "\tint ready = 0;\n\n"
         "\tif (getifaddrs(&ifa) != 0 || ifa == NULL) {\n"
         "\t\treturn 0;\n"
         "\t}\n"
         "\tfor (p = ifa; p != NULL; p = p->ifa_next) {\n"
         "\t\tif (p->ifa_name == NULL || strcmp(p->ifa_name, \"pdp_ip0\") != 0) {\n"
         "\t\t\tcontinue;\n"
         "\t\t}\n"
         "\t\tif ((p->ifa_flags & (IFF_UP | IFF_RUNNING)) != (IFF_UP | IFF_RUNNING)) {\n"
         "\t\t\tcontinue;\n"
         "\t\t}\n"
         "\t\tif (p->ifa_addr == NULL || p->ifa_addr->sa_family != AF_INET) {\n"
         "\t\t\tcontinue;\n"
         "\t\t}\n"
         "\t\tstruct sockaddr_in *sin = (struct sockaddr_in *)p->ifa_addr;\n"
         "\t\tif (sin->sin_addr.s_addr != 0) {\n"
         "\t\t\tready = 1;\n"
         "\t\t\tbreak;\n"
         "\t\t}\n"
         "\t}\n"
         "\tfreeifaddrs(ifa);\n"
         "\treturn ready;\n"
         "}\n\n"
         "static int\n"
         "tether_data_call_up(void)\n"
         "{\n"
         "\tif (ct_sysctl_int(\"kern.vayu.cellular_data\", 0) != 0) {\n"
         "\t\treturn 1;\n"
         "\t}\n"
         "\treturn g_hotspot_fix ? tether_pdp_if_ready() : 0;\n"
         "}"),

        ("tether_conn_status_activating",
         "CT_DATA_CONNECTION_ACTIVATING : CT_DATA_CONNECTION_INACTIVE",
         "\tint active = (tether_pdp_active() && if_nametoindex(\"pdp_ip0\") != 0) ? 1 : 0;\n"
         "\tchar apn[VAYU_CELL_OPERATOR_MAX];\n\n"
         "\t(void)cell;\n"
         "\tif (status == nil) {\n"
         "\t\treturn nil;\n"
         "\t}\n"
         "\t/* CTDataConnectionStatus (20F66): pdp, interfaceName, apnName, state, ipFamily, suspended, publicNetAllowed, contextType, transportType. */\n"
         "\ttether_set(status, @\"state\", @(active ? CT_DATA_CONNECTION_ACTIVE : CT_DATA_CONNECTION_INACTIVE));",
         "\tint pdp_ready = g_hotspot_fix ? tether_pdp_if_ready() : (if_nametoindex(\"pdp_ip0\") != 0);\n"
         "\tint active = (tether_pdp_active() && (pdp_ready || if_nametoindex(\"pdp_ip0\") != 0)) ? 1 : 0;\n"
         "\tint conn_state = active ? CT_DATA_CONNECTION_ACTIVE :\n"
         "\t    ((g_hotspot_fix && tether_asserted_now()) ? CT_DATA_CONNECTION_ACTIVATING : CT_DATA_CONNECTION_INACTIVE);\n"
         "\tchar apn[VAYU_CELL_OPERATOR_MAX];\n\n"
         "\t(void)cell;\n"
         "\tif (status == nil) {\n"
         "\t\treturn nil;\n"
         "\t}\n"
         "\t/* CTDataConnectionStatus (20F66): pdp, interfaceName, apnName, state, ipFamily, suspended, publicNetAllowed, contextType, transportType. */\n"
         "\ttether_set(status, @\"state\", @(conn_state));"),

        ("make_tethering_status_fix",
         "/* f38: carrier/user entitlement is SIM+registered",
         "\tint data_up = tether_data_call_up();\n"
         "\tint pdp_up = if_nametoindex(\"pdp_ip0\") != 0;\n"
         "\tint authenticated = (cell->sim_ready && data_up && pdp_up) ? 1 : 0;\n"
         "\tint failure = authenticated ? CT_TETHER_NO_ERROR : CT_TETHER_AUTH_FAILURE;\n"
         "\tstatic int last = -1;\n"
         "\tint now;\n\n"
         "\tif (status == nil) {\n"
         "\t\tctlog(\"tethering: CTTetheringStatus is not registered in this process\");\n"
         "\t\treturn nil;\n"
         "\t}\n"
         "\t/*\n"
         "\t * carrierEnabled is the operator's answer.  No carrier bundle is installed -- ctshimd answers\n"
         "\t * only the name keys of -copyCarrierBundleValue: -- so nothing restricts tethering; the only\n"
         "\t * real blocker a card can hit is the authentication step below.\n"
         "\t */\n"
         "\ttether_set(status, @\"carrierEnabled\", @(cell->sim_ready && cell->registered ? YES : NO));\n"
         "\ttether_set(status, @\"userAuthenticated\", @(authenticated));\n"
         "\ttether_set(status, @\"asserted\", @(tether_asserted_now() ? YES : NO));\n"
         "\ttether_set(status, @\"activationFailure\", @(failure));\n"
         "\ttether_set(status, @\"misPdpMaxHosts\", @(g_ct_tether_hosts));\n"
         "\ttether_set(status, @\"connectionAvailabilityStatus\",\n"
         "\t\tmake_tethering_connection_availability_status(cell));\n"
         "\ttether_set(status, @\"connectionStatus\", make_tethering_connection_status(cell));\n"
         "\t/* the one setter the dump shows by name: -[CTTetheringStatus setContext:] @ 0x18816ec64 */\n"
         "\t[status setContext:make_context()];\n\n"
         "\tnow = (authenticated << 3) | (tether_asserted_now() << 2) | (tether_data_call_up() << 1) |\n"
         "\t\ttether_interface_up();\n"
         "\tif (now != last) {\n"
         "\t\tlast = now;\n"
         "\t\tctlog(\"tethering: carrierEnabled=1 userAuthenticated=%d asserted=%d failure=%d hosts=%d \"\n"
         "\t\t\t\"data call=%s interface=%s\",\n"
         "\t\t\tauthenticated, tether_asserted_now(), failure, g_ct_tether_hosts,\n"
         "\t\t\ttether_data_call_up() ? \"up\" : \"down\",\n"
         "\t\t\ttether_interface_up() ? \"present\" : \"absent\");\n"
         "\t}",
         "\tint data_up = tether_data_call_up();\n"
         "\tint pdp_up = g_hotspot_fix ? tether_pdp_if_ready() : (if_nametoindex(\"pdp_ip0\") != 0);\n"
         "\tint carrier_en = (cell->sim_ready && cell->registered) ? 1 : 0;\n"
         "\t/* f38: carrier/user entitlement is SIM+registered, NOT whether WDS finished by boot t=24s;\n"
         "\t * reporting failure=2 (AUTH_FAILURE) early made misd disable com.apple.bootpd! */\n"
         "\tint authenticated = g_hotspot_fix ? (carrier_en || cell->sim_ready ? 1 : 0) :\n"
         "\t    ((cell->sim_ready && data_up && pdp_up) ? 1 : 0);\n"
         "\tint failure = authenticated ? CT_TETHER_NO_ERROR :\n"
         "\t    (g_hotspot_fix ? CT_TETHER_NOT_ALLOWED : CT_TETHER_AUTH_FAILURE);\n"
         "\tstatic int last = -1;\n"
         "\tint now;\n\n"
         "\tif (status == nil) {\n"
         "\t\tctlog(\"tethering: CTTetheringStatus is not registered in this process\");\n"
         "\t\treturn nil;\n"
         "\t}\n"
         "\ttether_set(status, @\"carrierEnabled\", @(carrier_en ? YES : NO));\n"
         "\ttether_set(status, @\"userAuthenticated\", @(authenticated));\n"
         "\ttether_set(status, @\"asserted\", @(tether_asserted_now() ? YES : NO));\n"
         "\ttether_set(status, @\"activationFailure\", @(failure));\n"
         "\ttether_set(status, @\"misPdpMaxHosts\", @(g_ct_tether_hosts));\n"
         "\ttether_set(status, @\"connectionAvailabilityStatus\",\n"
         "\t\tmake_tethering_connection_availability_status(cell));\n"
         "\ttether_set(status, @\"connectionStatus\", make_tethering_connection_status(cell));\n"
         "\t/* the one setter the dump shows by name: -[CTTetheringStatus setContext:] @ 0x18816ec64 */\n"
         "\t[status setContext:make_context()];\n\n"
         "\tnow = (carrier_en << 5) | (pdp_up << 4) | (authenticated << 3) |\n"
         "\t    (tether_asserted_now() << 2) | (data_up << 1) | tether_interface_up();\n"
         "\tif (now != last) {\n"
         "\t\tlast = now;\n"
         "\t\tctlog(\"tethering: carrierEnabled=%d userAuthenticated=%d asserted=%d failure=%d hosts=%d \"\n"
         "\t\t\t\"data call=%s pdp_ip0=%s bridge=%s\",\n"
         "\t\t\tcarrier_en, authenticated, tether_asserted_now(), failure, g_ct_tether_hosts,\n"
         "\t\t\tdata_up ? \"up\" : \"down\", pdp_up ? \"ready\" : \"down\",\n"
         "\t\t\ttether_interface_up() ? \"present\" : \"absent\");\n"
         "\t}"),

        ("tether_iface_name_selectors",
         "copyTetheringInterfaceName",
         "\tif ([sel hasPrefix:@\"getTetheringInterfaceName\"]) {\n"
         "\t\t*object_out = @\"pdp_ip0\";\n"
         "\t\treturn 1;\n"
         "\t}",
         "\tif ([sel hasPrefix:@\"getTetheringInterfaceName\"] ||\n"
         "\t    (g_hotspot_fix && ([sel hasPrefix:@\"copyTetheringInterfaceName\"] ||\n"
         "\t                       [sel hasPrefix:@\"tetheringInterfaceName\"]))) {\n"
         "\t\t*object_out = @\"pdp_ip0\";\n"
         "\t\treturn 1;\n"
         "\t}"),

        ("sms_ready_state_and_smsc_reply",
         "g_sms_fix && [sel hasPrefix:@\"getSmsReadyState\"]",
         "\tif ([sel hasPrefix:@\"getSIMStatus\"] || [sel hasPrefix:@\"getSimStatus\"]) {\n"
         "\t\treturn sim_status_string(&cell);\n"
         "\t}",
         "\tif (g_sms_fix && [sel hasPrefix:@\"getSmsReadyState\"]) {\n"
         "\t\tint ready = (cell.sim_ready && access(\"/dev/\" VAYU_SMS_DEVICE, R_OK) == 0) ? 1 : 0;\n"
         "\t\t*scalar_out = (NSUInteger)ready;\n"
         "\t\treturn @(ready ? YES : NO);\n"
         "\t}\n"
         "\tif (g_sms_fix && [sel hasPrefix:@\"getSmscAddress\"]) {\n"
         "\t\treturn @\"\";\n"
         "\t}\n"
         "\tif ([sel hasPrefix:@\"getSIMStatus\"] || [sel hasPrefix:@\"getSimStatus\"]) {\n"
         "\t\treturn sim_status_string(&cell);\n"
         "\t}"),

        ("register_initial_tethering_push",
         "/* f38: push initial tethering state",
         "\t\tif ([sel isEqualToString:@\"registerForNotifications:completion:\"]) {\n"
         "\t\t\t/* A client that registers after /dev/vayu-cell is already readable gets the\n"
         "\t\t\t * current record without waiting for the next change. */\n"
         "\t\t\tCTShimClient *client = client_for_connection(connection);\n"
         "\t\t\tif (client != nil && g_have_cell) {\n"
         "\t\t\t\tcell_state snapshot = g_last_cell;\n"
         "\t\t\t\tdispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC),\n"
         "\t\t\t\t    dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{\n"
         "\t\t\t\t\tnotify_one_client(client, &snapshot);\n"
         "\t\t\t\t});\n"
         "\t\t\t}\n"
         "\t\t}",
         "\t\tif ([sel isEqualToString:@\"registerForNotifications:completion:\"]) {\n"
         "\t\t\t/* A client that registers after /dev/vayu-cell is already readable gets the\n"
         "\t\t\t * current record without waiting for the next change. */\n"
         "\t\t\tCTShimClient *client = client_for_connection(connection);\n"
         "\t\t\tif (client != nil && g_have_cell) {\n"
         "\t\t\t\tcell_state snapshot = g_last_cell;\n"
         "\t\t\t\tdispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC),\n"
         "\t\t\t\t    dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{\n"
         "\t\t\t\t\tnotify_one_client(client, &snapshot);\n"
         "\t\t\t\t\t/* f38: push initial tethering state so misd learns pdp_ip0 status immediately. */\n"
         "\t\t\t\t\tif (g_hotspot_fix && g_ct_tether &&\n"
         "\t\t\t\t\t    (client_wants(client, @\"tetheringStatus:\") ||\n"
         "\t\t\t\t\t     client_wants(client, @\"tetheringStatus:connectionType:\") ||\n"
         "\t\t\t\t\t     client_wants(client, @\"connectionStateChanged:connection:dataConnectionStatusInfo:\"))) {\n"
         "\t\t\t\t\t\tnotify_tethering_clients();\n"
         "\t\t\t\t\t}\n"
         "\t\t\t\t});\n"
         "\t\t\t}\n"
         "\t\t}"),

        ("poll_state_pdp_ready_bit",
         "(g_hotspot_fix && tether_pdp_if_ready() ? 16 : 0)",
         "\tif (g_ct_tether) {\n"
         "\t\tstatic int last_tether_state = -1;\n"
         "\t\tint tether_state = (tether_asserted_now() ? 1 : 0) |\n"
         "\t\t    (tether_data_call_up() ? 2 : 0) |\n"
         "\t\t    (if_nametoindex(\"pdp_ip0\") != 0 ? 4 : 0) |\n"
         "\t\t    (tether_interface_up() ? 8 : 0);\n\n"
         "\t\tif (tether_state != last_tether_state) {\n"
         "\t\t\tlast_tether_state = tether_state;\n"
         "\t\t\tnotify_tethering_clients();\n"
         "\t\t}\n"
         "\t}",
         "\tif (g_ct_tether) {\n"
         "\t\tstatic int last_tether_state = -1;\n"
         "\t\tint tether_state = (tether_asserted_now() ? 1 : 0) |\n"
         "\t\t    (tether_data_call_up() ? 2 : 0) |\n"
         "\t\t    (if_nametoindex(\"pdp_ip0\") != 0 ? 4 : 0) |\n"
         "\t\t    (tether_interface_up() ? 8 : 0) |\n"
         "\t\t    (g_hotspot_fix && tether_pdp_if_ready() ? 16 : 0);\n\n"
         "\t\tif (tether_state != last_tether_state) {\n"
         "\t\t\tlast_tether_state = tether_state;\n"
         "\t\t\tnotify_tethering_clients();\n"
         "\t\t}\n"
         "\t}"),

        ("main_parse_f38_flags",
         "int f38 = ct_boot_flag_int(\"vayu_f38\");",
         "\t\tg_ct_tether = ct_boot_flag_int(\"ct_tether\");\n"
         "\t\tif (!g_ct_tether && nf15 != 0) g_ct_tether = 1;\n"
         "\t\tg_ct_tether_hosts = ct_boot_flag_int(\"ct_tether_hosts\");\n"
         "\t\tif (g_ct_tether_hosts <= 0) {\n"
         "\t\t\tg_ct_tether_hosts = 1;\n"
         "\t\t}\n"
         "\t\tg_ctshim_idle = bootarg_eq_one(\"vayu_ctshim_idle\") || (nf15 != 0);\n"
         "\t\tctlog(\"flags: ct_lte=%d ct_policy=%d ct_tether=%d (hosts %d) vayu_ctshim_idle=%d\", g_ct_lte, g_ct_policy,\n"
         "\t\t    g_ct_tether, g_ct_tether_hosts, g_ctshim_idle);",
         "\t\tint f38 = ct_boot_flag_int(\"vayu_f38\");\n"
         "\t\tint hf = ct_boot_arg_int(\"vayu_hotspot_fix\");\n"
         "\t\tg_hotspot_fix = (hf >= 0) ? (hf != 0) : (f38 != 0);\n"
         "\t\tint sf = ct_boot_arg_int(\"vayu_sms_fix\");\n"
         "\t\tg_sms_fix = (sf >= 0) ? (sf != 0) : (f38 != 0);\n"
         "\t\tint ct_tether_arg = ct_boot_arg_int(\"ct_tether\");\n"
         "\t\tg_ct_tether = (ct_tether_arg >= 0) ? (ct_tether_arg != 0) : ((nf15 != 0 || g_hotspot_fix) ? 1 : 0);\n"
         "\t\tg_ct_tether_hosts = ct_boot_flag_int(\"ct_tether_hosts\");\n"
         "\t\tif (g_ct_tether_hosts <= 0) {\n"
         "\t\t\tg_ct_tether_hosts = g_hotspot_fix ? 5 : 1;\n"
         "\t\t}\n"
         "\t\tg_ctshim_idle = bootarg_eq_one(\"vayu_ctshim_idle\") || (nf15 != 0);\n"
         "\t\tctlog(\"flags: ct_lte=%d ct_policy=%d ct_tether=%d (hosts %d) vayu_ctshim_idle=%d vayu_hotspot_fix=%d vayu_sms_fix=%d\",\n"
         "\t\t    g_ct_lte, g_ct_policy, g_ct_tether, g_ct_tether_hosts, g_ctshim_idle, g_hotspot_fix, g_sms_fix);"),
    ])

    # =========================================================================
    # 2b. PERSONAL HOTSPOT: vayu_wifi.c + vayu_wifi_ap.c + init.c
    # =========================================================================
    patch_file(tree_dir, "bsd/dev/vayu_wifi.c", [
        ("f38_wifi_ap_default",
         "/* f38: vayu_hotspot_fix / vayu_f38 enables SoftAP ap1",
         "\tPE_parse_boot_argn(\"vayu_wifi_ap\", &vayu_ap_mode, sizeof(vayu_ap_mode));",
         "\t/* f38: vayu_hotspot_fix / vayu_f38 enables SoftAP ap1 unless vayu_wifi_ap=0. */\n"
         "\t{\n"
         "\t\tuint32_t f38 = 0, hf = 0;\n"
         "\t\t(void)PE_parse_boot_argn(\"vayu_f38\", &f38, sizeof(f38));\n"
         "\t\thf = f38 != 0 ? 1u : 0u;\n"
         "\t\t(void)PE_parse_boot_argn(\"vayu_hotspot_fix\", &hf, sizeof(hf));\n"
         "\t\tif (hf != 0) vayu_ap_mode = 1;\n"
         "\t}\n"
         "\tPE_parse_boot_argn(\"vayu_wifi_ap\", &vayu_ap_mode, sizeof(vayu_ap_mode));"),
    ])

    patch_file(tree_dir, "bsd/dev/vayu_wifi_ap.c", [
        ("f38_ap_reset_default",
         "/* f38: vayu_hotspot_fix / vayu_f38 enables SoftAP ap1",
         "\tPE_parse_boot_argn(\"vayu_wifi_ap\", &v, sizeof(v));",
         "\t/* f38: vayu_hotspot_fix / vayu_f38 enables SoftAP ap1 unless vayu_wifi_ap=0. */\n"
         "\t{\n"
         "\t\tuint32_t f38 = 0, hf = 0;\n"
         "\t\t(void)PE_parse_boot_argn(\"vayu_f38\", &f38, sizeof(f38));\n"
         "\t\thf = f38 != 0 ? 1u : 0u;\n"
         "\t\t(void)PE_parse_boot_argn(\"vayu_hotspot_fix\", &hf, sizeof(hf));\n"
         "\t\tif (hf != 0) v = 1;\n"
         "\t}\n"
         "\tPE_parse_boot_argn(\"vayu_wifi_ap\", &v, sizeof(v));"),
    ])

    patch_file(ul_dir, "init.c", [
        ("f38_hotspot_prepare_default",
         "boot_number(\"vayu_hotspot_fix\"",
         "\tif (boot_number(\"vayu_hotspot\", boot_number(\"vayu_net_f15\", 0) != 0 ? 1 : 0) == 0) {",
         "\tlong hf_def = boot_number(\"vayu_hotspot_fix\", boot_number(\"vayu_f38\", 0) != 0 ? 1 : 0);\n"
         "\tif (boot_number(\"vayu_hotspot\", (boot_number(\"vayu_net_f15\", 0) != 0 || hf_def != 0) ? 1 : 0) == 0) {"),
    ])

    # =========================================================================
    # 3. LTE DATA: vayu_cell_data.c + vayu_cell_net.c + net_test.m
    # =========================================================================
    patch_file(tree_dir, "bsd/dev/vayu_cell_data.c", [
        ("lte_fix_var",
         "static uint32_t cell_lte_fix;",
         "static uint32_t cell_roam_fix;          /* f37 (vayu_cell_roam_fix=1): reset sub_done, WDS 0x22 ind, recover DATA_FAILED */",
         "static uint32_t cell_roam_fix;          /* f37 (vayu_cell_roam_fix=1): reset sub_done, WDS 0x22 ind, recover DATA_FAILED */\n"
         "static uint32_t cell_lte_fix;           /* f38 (vayu_lte_fix=1): clean WDA DL agg=0 params & benign 0x3f note */"),

        ("wda_say_applied_benign_0x3f",
         "DL agg=0 delivers unaggregated bare IP",
         "\tif (resp->dl_size_valid && resp->dl_size != req->downlink_max_size) {\n"
         "\t\t/* 0x3f is what m2's reply carried for a request of 0x3800, and no IPv4 packet fits in\n"
         "\t\t * it: with a bound like that the modem can only hand the AP pieces, which is what the\n"
         "\t\t * EP11 buffers held (4..28 bytes, no whole packet).  Not a guess about the modem -- the\n"
         "\t\t * two numbers are printed and the run that wants one element per buffer asks for it. */\n"
         "\t\tsay(\"vayu-cell-data: WDA: the modem applied downlink max size %#x, the request was %#x%s; \"\n"
         "\t\t    \"a buffer limit below an MTU cannot carry a whole packet, and vayu_cell_wda_dl_agg=0 \"\n"
         "\t\t    \"asks for one element per buffer instead\\n\", resp->dl_size, req->downlink_max_size,\n"
         "\t\t    resp->dl_size < 1500 ? \" (below an Ethernet MTU)\" : \"\");\n"
         "\t}",
         "\tif (resp->dl_size_valid && resp->dl_size != req->downlink_max_size) {\n"
         "\t\tif (cell_lte_fix != 0 && resp->dl_valid && resp->dl == 0) {\n"
         "\t\t\tsay(\"vayu-cell-data: WDA: modem returned TLV 0x16=%#x with DL agg=0 (asked %#x): \"\n"
         "\t\t\t    \"DL agg=0 delivers unaggregated bare IP frames up to WAN_RX buffer size (16384 B)\\n\",\n"
         "\t\t\t    resp->dl_size, req->downlink_max_size);\n"
         "\t\t} else {\n"
         "\t\t\tsay(\"vayu-cell-data: WDA: the modem applied downlink max size %#x, the request was %#x%s; \"\n"
         "\t\t\t    \"a buffer limit below an MTU cannot carry a whole packet, and vayu_cell_wda_dl_agg=0 \"\n"
         "\t\t\t    \"asks for one element per buffer instead\\n\", resp->dl_size, req->downlink_max_size,\n"
         "\t\t\t    resp->dl_size < 1500 ? \" (below an Ethernet MTU)\" : \"\");\n"
         "\t\t}\n"
         "\t}"),

        ("wda_dl_agg0_params_and_f38",
         "PE_parse_boot_argn(\"vayu_lte_fix\", &cell_lte_fix",
         "\t\t{\n"
         "\t\t\tuint32_t f37 = 0;\n"
         "\t\t\tif (PE_parse_boot_argn(\"vayu_f37\", &f37, sizeof(f37)) && f37 != 0) data.wda_dl_agg = 0;\n"
         "\t\t}\n"
         "\t\tv = data.wda_dl_agg;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_cell_wda_dl_agg\", &v, sizeof(v)) && v <= 0x11) {\n"
         "\t\t\tdata.wda_dl_agg = v;\n"
         "\t\t}",
         "\t\t{\n"
         "\t\t\tuint32_t f37 = 0, f38 = 0;\n"
         "\t\t\tif (PE_parse_boot_argn(\"vayu_f37\", &f37, sizeof(f37)) && f37 != 0) data.wda_dl_agg = 0;\n"
         "\t\t\tif (PE_parse_boot_argn(\"vayu_f38\", &f38, sizeof(f38)) && f38 != 0) cell_lte_fix = 1;\n"
         "\t\t\tPE_parse_boot_argn(\"vayu_lte_fix\", &cell_lte_fix, sizeof(cell_lte_fix));\n"
         "\t\t\tif (cell_lte_fix != 0) {\n"
         "\t\t\t\tdata.wda_dl_agg = 0;\n"
         "\t\t\t\tuint32_t tmp = 0;\n"
         "\t\t\t\tif (!PE_parse_boot_argn(\"vayu_cell_wda_dl_datagrams\", &tmp, sizeof(tmp))) {\n"
         "\t\t\t\t\tdata.wda_dl_datagrams = 1;\n"
         "\t\t\t\t}\n"
         "\t\t\t\tif (!PE_parse_boot_argn(\"vayu_cell_wda_dl_size\", &tmp, sizeof(tmp))) {\n"
         "\t\t\t\t\tdata.wda_dl_size = VAYU_BBQ_WDA_DL_SIZE_FIX;\n"
         "\t\t\t\t}\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t\tv = data.wda_dl_agg;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_cell_wda_dl_agg\", &v, sizeof(v)) && v <= 0x11) {\n"
         "\t\t\tdata.wda_dl_agg = v;\n"
         "\t\t}"),
    ])

    patch_file(tree_dir, "bsd/dev/vayu_cell_net.c", [
        ("cell_net_lte_fix_var",
         "static uint32_t cell_lte_fix;",
         "int vayu_cell_ipv6_override;",
         "int vayu_cell_ipv6_override;\n"
         "static uint32_t cell_lte_fix;           /* f38 (vayu_lte_fix=1): RX MRU >= 1500 + unconditional default route reassert */"),

        ("cell_net_reassert_thread_fix",
         "/* f38: en0 may have overwritten kernel default route",
         "\t\tif (do_reassert) {\n"
         "\t\t\tif (cell_net.default_route && applied.fully_configured && !applied.route_set &&\n"
         "\t\t\t    applied.gateway != 0) {\n"
         "\t\t\t\tapplied.route_set = cell_net_route_add(applied.gateway);\n"
         "\t\t\t}\n"
         "\t\t} else {",
         "\t\tif (do_reassert) {\n"
         "\t\t\t/* f38: en0 may have overwritten kernel default route while applied.route_set stayed true. */\n"
         "\t\t\tif (cell_net.default_route && applied.fully_configured && applied.gateway != 0 &&\n"
         "\t\t\t    (!applied.route_set || cell_lte_fix != 0)) {\n"
         "\t\t\t\tif (cell_lte_fix != 0 && applied.route_set) {\n"
         "\t\t\t\t\tcell_net_route_delete(applied.gateway);\n"
         "\t\t\t\t}\n"
         "\t\t\t\tapplied.route_set = cell_net_route_add(applied.gateway);\n"
         "\t\t\t}\n"
         "\t\t} else {"),

        ("cell_net_parse_lte_fix",
         "vayu_lte_fix=1: RX MRU",
         "\t\tPE_parse_boot_argn(\"vayu_cell_ping\", &ping, sizeof(ping));",
         "\t\t{\n"
         "\t\t\tuint32_t f38 = 0;\n"
         "\t\t\tif (PE_parse_boot_argn(\"vayu_f38\", &f38, sizeof(f38)) && f38 != 0) cell_lte_fix = 1;\n"
         "\t\t\tPE_parse_boot_argn(\"vayu_lte_fix\", &cell_lte_fix, sizeof(cell_lte_fix));\n"
         "\t\t\tif (cell_lte_fix != 0) {\n"
         "\t\t\t\tsay(\"vayu-cell-net: vayu_lte_fix=1: RX MRU >= 1500 B + unconditional default-route reassert\\n\");\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t\tPE_parse_boot_argn(\"vayu_cell_ping\", &ping, sizeof(ping));"),

        ("cell_net_rx_mru_fix",
         "size_t rx_limit = ifnet_mtu(ifp);",
         "\tifp = cell_net.ifp;\n"
         "\tif (ifp == NULL || total > ifnet_mtu(ifp) ||\n"
         "\t    (ifnet_flags(ifp) & (IFF_UP | IFF_RUNNING)) != (IFF_UP | IFF_RUNNING)) {\n"
         "\t\tcell_net.rx_dropped++;\n"
         "\t\treturn;\n"
         "\t}",
         "\tifp = cell_net.ifp;\n"
         "\tif (ifp == NULL ||\n"
         "\t    (ifnet_flags(ifp) & (IFF_UP | IFF_RUNNING)) != (IFF_UP | IFF_RUNNING)) {\n"
         "\t\tcell_net.rx_dropped++;\n"
         "\t\treturn;\n"
         "\t}\n"
         "\t{\n"
         "\t\tsize_t rx_limit = ifnet_mtu(ifp);\n"
         "\t\tif (cell_lte_fix != 0 && rx_limit < 1500u) {\n"
         "\t\t\trx_limit = 1500u;\n"
         "\t\t}\n"
         "\t\tif (total > rx_limit) {\n"
         "\t\t\tcell_net.rx_dropped++;\n"
         "\t\t\treturn;\n"
         "\t\t}\n"
         "\t}"),

        ("cell_net_reassert_fn_fix",
         "(!cell_net.applied.route_set || cell_lte_fix != 0)",
         "\tif (cell_net.thread_started && cell_net.default_route && cell_net.request.up &&\n"
         "\t    cell_net.applied.fully_configured && !cell_net.applied.route_set &&\n"
         "\t    cell_net.applied.gateway != 0) {",
         "\tif (cell_net.thread_started && cell_net.default_route && cell_net.request.up &&\n"
         "\t    cell_net.applied.fully_configured && (!cell_net.applied.route_set || cell_lte_fix != 0) &&\n"
         "\t    cell_net.applied.gateway != 0) {"),
    ])

    patch_file(ul_dir, "net_test.m", [
        ("net_test_lte_fix_failover_and_dns",
         "bool lte_fix =",
         "\tbool selftest = bootarg_is(\"vayu_cell_selftest=1\");\n"
         "\tbool ntp_en = bootarg_is(\"vayu_cell_ntp=1\");",
         "\tbool selftest = bootarg_is(\"vayu_cell_selftest=1\");\n"
         "\tbool ntp_en = bootarg_is(\"vayu_cell_ntp=1\");\n"
         "\tbool lte_fix = !bootarg_is(\"vayu_lte_fix=0\") && (bootarg_is(\"vayu_lte_fix=1\") || bootarg_is(\"vayu_f38=1\"));"),

        ("net_test_sig_order_and_dns_watch",
         "/* f38: check failover & Global/DNS BEFORE building sig",
         "\t\t\t\tNSString *sig = [NSString stringWithFormat:@\"%@|%@|%@|%@|%@|%d\",\n"
         "\t\t\t\t    ifname, ip, mask, gw, [servers componentsJoinedByString:@\",\"], use_rank_last ? 1 : 0];\n\n"
         "\t\t\t\t/* f37: monitor Global/IPv4 and en0 Link on every tick so outdoor Wi-Fi loss\n"
         "\t\t\t\t * immediately promotes pdp_ip0 (and returning home restores PrimaryRank=Last). */\n"
         "\t\t\t\tif (published) {\n"
         "\t\t\t\t\tNSDictionary *g4Now = CFBridgingRelease(SCDynamicStoreCopyValue(st, CFSTR(\"State:/Network/Global/IPv4\")));\n"
         "\t\t\t\t\tNSDictionary *en0Link = CFBridgingRelease(SCDynamicStoreCopyValue(st, CFSTR(\"State:/Network/Interface/en0/Link\")));\n"
         "\t\t\t\t\tNSDictionary *en0V4 = CFBridgingRelease(SCDynamicStoreCopyValue(st, CFSTR(\"State:/Network/Interface/en0/IPv4\")));\n"
         "\t\t\t\t\tNSString *primNow = [g4Now isKindOfClass:NSDictionary.class] ? g4Now[@\"PrimaryInterface\"] : nil;\n"
         "\t\t\t\t\tBOOL en0Active = [en0Link isKindOfClass:NSDictionary.class] && [en0Link[@\"Active\"] boolValue];\n"
         "\t\t\t\t\tBOOL en0HasIp = [en0V4 isKindOfClass:NSDictionary.class] && [en0V4[@\"Addresses\"] isKindOfClass:NSArray.class] && ((NSArray *)en0V4[@\"Addresses\"]).count > 0;\n"
         "\t\t\t\t\tif (use_rank_last && (primNow == nil || ([primNow isEqualToString:@\"en0\"] && !en0Active))) {\n"
         "\t\t\t\t\t\tprintf(\"net_test: cell-net: failover triggered (prim=%s en0Active=%d) -> promoting %s\\n\",\n"
         "\t\t\t\t\t\t    primNow ? primNow.UTF8String : \"(none)\", en0Active ? 1 : 0, ifbuf);\n"
         "\t\t\t\t\t\tuse_rank_last = false;\n"
         "\t\t\t\t\t\tlastSig = nil;\n"
         "\t\t\t\t\t} else if (!use_rank_last && en0Active && en0HasIp) {\n"
         "\t\t\t\t\t\tprintf(\"net_test: cell-net: en0 back active with IPv4 -> restoring %s PrimaryRank=Last\\n\", ifbuf);\n"
         "\t\t\t\t\t\tuse_rank_last = true;\n"
         "\t\t\t\t\t\tlastSig = nil;\n"
         "\t\t\t\t\t}\n"
         "\t\t\t\t}",
         "\t\t\t\t/* f38: check failover & Global/DNS BEFORE building sig so lastSig always matches published rank. */\n"
         "\t\t\t\tif (published) {\n"
         "\t\t\t\t\tNSDictionary *g4Now = CFBridgingRelease(SCDynamicStoreCopyValue(st, CFSTR(\"State:/Network/Global/IPv4\")));\n"
         "\t\t\t\t\tNSDictionary *en0Link = CFBridgingRelease(SCDynamicStoreCopyValue(st, CFSTR(\"State:/Network/Interface/en0/Link\")));\n"
         "\t\t\t\t\tNSDictionary *en0V4 = CFBridgingRelease(SCDynamicStoreCopyValue(st, CFSTR(\"State:/Network/Interface/en0/IPv4\")));\n"
         "\t\t\t\t\tNSString *primNow = [g4Now isKindOfClass:NSDictionary.class] ? g4Now[@\"PrimaryInterface\"] : nil;\n"
         "\t\t\t\t\tBOOL en0Active = [en0Link isKindOfClass:NSDictionary.class] && [en0Link[@\"Active\"] boolValue];\n"
         "\t\t\t\t\tBOOL en0HasIp = [en0V4 isKindOfClass:NSDictionary.class] && [en0V4[@\"Addresses\"] isKindOfClass:NSArray.class] && ((NSArray *)en0V4[@\"Addresses\"]).count > 0;\n"
         "\t\t\t\t\tBOOL en0Lost = lte_fix ? (!en0Active || !en0HasIp) : !en0Active;\n"
         "\t\t\t\t\tif (use_rank_last && (primNow == nil || ([primNow isEqualToString:@\"en0\"] && en0Lost))) {\n"
         "\t\t\t\t\t\tprintf(\"net_test: cell-net: failover triggered (prim=%s en0Active=%d en0HasIp=%d) -> promoting %s\\n\",\n"
         "\t\t\t\t\t\t    primNow ? primNow.UTF8String : \"(none)\", en0Active ? 1 : 0, en0HasIp ? 1 : 0, ifbuf);\n"
         "\t\t\t\t\t\tuse_rank_last = false;\n"
         "\t\t\t\t\t\tlastSig = nil;\n"
         "\t\t\t\t\t} else if (!use_rank_last && en0Active && en0HasIp) {\n"
         "\t\t\t\t\t\tprintf(\"net_test: cell-net: en0 back active with IPv4 -> restoring %s PrimaryRank=Last\\n\", ifbuf);\n"
         "\t\t\t\t\t\tuse_rank_last = true;\n"
         "\t\t\t\t\t\tlastSig = nil;\n"
         "\t\t\t\t\t} else if (lte_fix && [primNow isEqualToString:ifname]) {\n"
         "\t\t\t\t\t\tNSDictionary *gdNow = CFBridgingRelease(SCDynamicStoreCopyValue(st, CFSTR(\"State:/Network/Global/DNS\")));\n"
         "\t\t\t\t\t\tNSArray *gdAddrs = [gdNow isKindOfClass:NSDictionary.class] ? gdNow[@\"ServerAddresses\"] : nil;\n"
         "\t\t\t\t\t\tif (![gdAddrs isKindOfClass:NSArray.class] || gdAddrs.count == 0) {\n"
         "\t\t\t\t\t\t\tprintf(\"net_test: cell-net: Global/DNS empty while %s is primary -> republishing\\n\", ifbuf);\n"
         "\t\t\t\t\t\t\tlastSig = nil;\n"
         "\t\t\t\t\t\t}\n"
         "\t\t\t\t\t}\n"
         "\t\t\t\t}\n"
         "\t\t\t\tNSString *sig = [NSString stringWithFormat:@\"%@|%@|%@|%@|%@|%d\",\n"
         "\t\t\t\t    ifname, ip, mask, gw, [servers componentsJoinedByString:@\",\"], use_rank_last ? 1 : 0];"),
    ])

    # =========================================================================
    # 4. SMS + BLASTDOOR: vayu_sms.c (+ optional kern_minimac.c check)
    # =========================================================================
    patch_file(tree_dir, "bsd/dev/vayu_sms.c", [
        ("sms_fix_fields",
         "uint32_t sms_fix;",
         "\tuint32_t real;                          /* vayu_sms_real=1: the whole SMS path, see the header */",
         "\tuint32_t real;                          /* vayu_sms_real=1: the whole SMS path, see the header */\n"
         "\tuint32_t sms_fix;                       /* f38 (vayu_sms_fix=1): skip error-47 sweep storm, 5s retry, quiet 0-msg dedupe */\n"
         "\tbool store_not_ready;                   /* last List failed with QMI error 47 (DEVICE_NOT_READY) */\n"
         "\tuint32_t not_ready_retries;\n"
         "\tuint32_t list_last_count;               /* last logged count for quiet refresh dedupe */\n"
         "\tbool list_count_logged;"),

        ("sms_list_error47_and_dedupe",
         "bool any_listed = false;",
         "\tuint32_t tag_count = 0, found = 0;\n",
         "\tuint32_t tag_count = 0, found = 0;\n\tbool any_listed = false;\n"),

        ("sms_list_body_fix",
         "/* f38: on initial/explicit sweep",
         "\t\t\tsay(\"vayu-sms: list messages: tag %u answered; storage %u lists %u message(s)\\n\",\n"
         "\t\t\t    (unsigned int)tags[attempt], (unsigned int)storage, (unsigned int)list.count);\n"
         "\t\t\tfor (uint32_t i = 0; i < list.count; i++) {\n"
         "\t\t\t\tif (sms.stop) {\n"
         "\t\t\t\t\tbreak;\n"
         "\t\t\t\t}\n"
         "\t\t\t\tif (list.entry[i].tag != VAYU_SMS_QMI_TAG_MT_READ &&\n"
         "\t\t\t\t    list.entry[i].tag != VAYU_SMS_QMI_TAG_MT_NOT_READ) {\n"
         "\t\t\t\t\tcontinue;\n"
         "\t\t\t\t}\n"
         "\t\t\t\tif (sms_read_index(storage, list.entry[i].index, true) > 0) {\n"
         "\t\t\t\t\tlisted_now++;\n"
         "\t\t\t\t}\n"
         "\t\t\t}\n"
         "\t\t\treturn listed_now;\n"
         "\t\t}\n"
         "\t}\n"
         "\tif (!quiet) {\n"
         "\t\tsay(\"vayu-sms: list messages is not answered; sweeping the first %u indices of storage %u\\n\",\n"
         "\t\t    (unsigned int)sms.scan_max, (unsigned int)storage);\n"
         "\t}",
         "\t\t\tany_listed = true;\n"
         "\t\t\tsms.store_not_ready = false;\n"
         "\t\t\tsms.not_ready_retries = 0;\n"
         "\t\t\t/* f38: suppress 60 s log spam on quiet refreshes when storage count stays 0. */\n"
         "\t\t\tif (!sms.sms_fix || !quiet || !sms.list_count_logged ||\n"
         "\t\t\t    list.count != 0 || sms.list_last_count != list.count) {\n"
         "\t\t\t\tsay(\"vayu-sms: list messages: tag %u answered; storage %u lists %u message(s)\\n\",\n"
         "\t\t\t\t    (unsigned int)tags[attempt], (unsigned int)storage, (unsigned int)list.count);\n"
         "\t\t\t\tsms.list_last_count = list.count;\n"
         "\t\t\t\tsms.list_count_logged = true;\n"
         "\t\t\t}\n"
         "\t\t\tfor (uint32_t i = 0; i < list.count; i++) {\n"
         "\t\t\t\tif (sms.stop) {\n"
         "\t\t\t\t\tbreak;\n"
         "\t\t\t\t}\n"
         "\t\t\t\tif (list.entry[i].tag != VAYU_SMS_QMI_TAG_MT_READ &&\n"
         "\t\t\t\t    list.entry[i].tag != VAYU_SMS_QMI_TAG_MT_NOT_READ) {\n"
         "\t\t\t\t\tcontinue;\n"
         "\t\t\t\t}\n"
         "\t\t\t\tif (sms_read_index(storage, list.entry[i].index, true) > 0) {\n"
         "\t\t\t\t\tlisted_now++;\n"
         "\t\t\t\t}\n"
         "\t\t\t}\n"
         "\t\t\t/* f38: on initial/explicit sweep with list_mode==0 and 0 unread, also check tag 0 (MT_READ). */\n"
         "\t\t\tif (sms.sms_fix != 0 && !quiet && sms.list_mode == 0 && list.count == 0 &&\n"
         "\t\t\t    attempt + 1 < tag_count) {\n"
         "\t\t\t\tcontinue;\n"
         "\t\t\t}\n"
         "\t\t\treturn listed_now;\n"
         "\t\t} else if (sms.sms_fix != 0 && response.result.error == 47) {\n"
         "\t\t\tsms.store_not_ready = true;\n"
         "\t\t\tbreak;\n"
         "\t\t}\n"
         "\t}\n"
         "\tif (any_listed) {\n"
         "\t\treturn 0;\n"
         "\t}\n"
         "\tif (sms.sms_fix != 0 && sms.store_not_ready) {\n"
         "\t\tif (!quiet) {\n"
         "\t\t\tsay(\"vayu-sms: storage %u not ready yet (QMI error 47, USIM initializing); \"\n"
         "\t\t\t    \"skipping Raw Read sweep, retrying in 5 s\\n\", (unsigned int)storage);\n"
         "\t\t}\n"
         "\t\treturn 0;\n"
         "\t}\n"
         "\tif (!quiet) {\n"
         "\t\tsay(\"vayu-sms: list messages is not answered; sweeping the first %u indices of storage %u\\n\",\n"
         "\t\t    (unsigned int)sms.scan_max, (unsigned int)storage);\n"
         "\t}"),

        ("sms_early_retry_schedule",
         "sms.not_ready_retries < 6",
         "\t(void)sms_refresh_store((uint8_t)sms.store, false);\n"
         "\tsms.next_refresh_ms = now_ms() + (uint64_t)sms.refresh_s * 1000;",
         "\t(void)sms_refresh_store((uint8_t)sms.store, false);\n"
         "\tif (sms.sms_fix != 0 && sms.store_not_ready && sms.not_ready_retries < 6) {\n"
         "\t\tsms.not_ready_retries++;\n"
         "\t\tsms.next_refresh_ms = now_ms() + 5000;\n"
         "\t} else {\n"
         "\t\tsms.next_refresh_ms = now_ms() + (uint64_t)sms.refresh_s * 1000;\n"
         "\t}"),

        ("sms_loop_early_retry",
         "/* f38: continue 5 s retry until USIM ready */",
         "\t\tif (sms.refresh_s != 0 && now_ms() >= sms.next_refresh_ms) {\n"
         "\t\t\tsms.next_refresh_ms = now_ms() + (uint64_t)sms.refresh_s * 1000;\n"
         "\t\t\t(void)sms_refresh_store((uint8_t)sms.store, true);\n"
         "\t\t\tcontinue;\n"
         "\t\t}",
         "\t\tif (sms.refresh_s != 0 && now_ms() >= sms.next_refresh_ms) {\n"
         "\t\t\t(void)sms_refresh_store((uint8_t)sms.store, true);\n"
         "\t\t\t/* f38: continue 5 s retry until USIM ready */\n"
         "\t\t\tif (sms.sms_fix != 0 && sms.store_not_ready && sms.not_ready_retries < 6) {\n"
         "\t\t\t\tsms.not_ready_retries++;\n"
         "\t\t\t\tsms.next_refresh_ms = now_ms() + 5000;\n"
         "\t\t\t} else {\n"
         "\t\t\t\tsms.next_refresh_ms = now_ms() + (uint64_t)sms.refresh_s * 1000;\n"
         "\t\t\t}\n"
         "\t\t\tcontinue;\n"
         "\t\t}"),

        ("sms_parse_sms_fix",
         "vayu_sms_fix=1: error-47 5s retry",
         "\t\tsms.strict = strict == 1;\n"
         "\t\tsms.real = real;",
         "\t\tsms.strict = strict == 1;\n"
         "\t\tsms.real = real;\n"
         "\t\t{\n"
         "\t\t\tuint32_t f38 = 0, sf = 0;\n"
         "\t\t\tif (PE_parse_boot_argn(\"vayu_f38\", &f38, sizeof(f38)) && f38 != 0) sf = 1;\n"
         "\t\t\tPE_parse_boot_argn(\"vayu_sms_fix\", &sf, sizeof(sf));\n"
         "\t\t\tsms.sms_fix = sf;\n"
         "\t\t\tsms.store_not_ready = false;\n"
         "\t\t\tsms.not_ready_retries = 0;\n"
         "\t\t\tsms.list_last_count = 0;\n"
         "\t\t\tsms.list_count_logged = false;\n"
         "\t\t\tif (sms.sms_fix != 0) {\n"
         "\t\t\t\tsay(\"vayu-sms: vayu_sms_fix=1: error-47 5s retry, quiet 0-msg dedupe, tag-0 check\\n\");\n"
         "\t\t\t}\n"
         "\t\t}"),
    ])

    # Optional: verify vayu_sandbox_blastdoor.h wiring in bsd/kern/kern_minimac.c when full XNU tree is given
    mm_path = os.path.join(tree_dir, "bsd/kern/kern_minimac.c")
    if os.path.exists(mm_path):
        import re
        mm = open(mm_path, "r").read()
        if "vayu_sandbox_blastdoor.h" in mm:
            m = re.search(
                r'(PE_parse_boot_argn\((?:VAYU_SANDBOX_BLASTDOOR_BOOTARG|"vayu_blastdoor"),\s*&([A-Za-z_][A-Za-z0-9_]*),)',
                mm,
            )
            if m and "/* f38: vayu_f38=1 enables vayu_blastdoor=1 */" not in mm:
                var = m.group(2)
                old = m.group(1)
                patch_file(tree_dir, "bsd/kern/kern_minimac.c", [
                    ("f38_blastdoor_default",
                     "/* f38: vayu_f38=1 enables vayu_blastdoor=1 */",
                     old,
                     "/* f38: vayu_f38=1 enables vayu_blastdoor=1 */\n"
                     f"\t{{ uint32_t _f38 = 0; if (PE_parse_boot_argn(\"vayu_f38\", &_f38, sizeof(_f38)) && _f38 != 0) {var} = 1; }}\n\t"
                     + old),
                ])
            else:
                print("  [OK] bsd/kern/kern_minimac.c: vayu_sandbox_blastdoor.h already integrated")
        else:
            print("  [WARN] bsd/kern/kern_minimac.c exists but does NOT include vayu_sandbox_blastdoor.h!")
    else:
        print(f"  [SKIP] bsd/kern/kern_minimac.c (not in {tree_dir}; verify on build VM tree)")


def main():
    ap = argparse.ArgumentParser(description="Apply f38 n05 cellular/calls/hotspot/SMS patches (idempotent).")
    ap.add_argument("--tree", default=DEFAULT_TREE, help="Path to XNU kernel tree")
    ap.add_argument("--ul", default=DEFAULT_UL, help="Path to userland src directory")
    args = ap.parse_args()
    print(f"Applying f38 n05 patches (tree={args.tree}, ul={args.ul})...")
    apply_all(args.tree, args.ul)
    print("[DONE] All f38 n05 patches applied cleanly!")


if __name__ == "__main__":
    main()
