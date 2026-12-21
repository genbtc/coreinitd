#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "unit_loader.h"
#include "unit_verbs.h"

static int failures = 0;

static void expect_class(const char *label, UnitSection section, const char *key, VerbClass want) {
    char msg[320];
    VerbClass got = unit_verb_classify(section, key, msg, sizeof(msg));
    if (got != want) {
        fprintf(stderr, "%s: [%s] %s= class %d, want %d (%s)\n",
                label, unit_section_name(section), key, got, want, msg);
        failures++;
    }
}

static void expect_msg_contains(const char *label, UnitSection section, const char *key, const char *needle) {
    char msg[320];
    unit_verb_classify(section, key, msg, sizeof(msg));
    if (!strstr(msg, needle)) {
        fprintf(stderr, "%s: message '%s' does not contain '%s'\n", label, msg, needle);
        failures++;
    }
}

int main(void) {
    /* Implemented verbs are silent. */
    expect_class("ExecStart", UNIT_SECTION_SERVICE, "ExecStart", VERB_CLASS_OK);
    expect_class("ListenStream", UNIT_SECTION_SOCKET, "ListenStream", VERB_CLASS_OK);
    expect_class("OnBootSec", UNIT_SECTION_TIMER, "OnBootSec", VERB_CLASS_OK);
    expect_class("case-insensitive", UNIT_SECTION_SERVICE, "execstart", VERB_CLASS_OK);

    /* Parsed but ignored at runtime. */
    expect_class("After", UNIT_SECTION_UNIT, "After", VERB_CLASS_OK);
    expect_class("ExecStartPre", UNIT_SECTION_SERVICE, "ExecStartPre", VERB_CLASS_OK);
    expect_class("Type", UNIT_SECTION_SERVICE, "Type", VERB_CLASS_PARSED_ONLY);
    expect_class("SocketMode", UNIT_SECTION_SOCKET, "SocketMode", VERB_CLASS_PARSED_ONLY);
    expect_class("WantedBy", UNIT_SECTION_INSTALL, "WantedBy", VERB_CLASS_OK);

    /* Real systemd verbs not parsed yet, including prefix patterns. */
    expect_class("CapabilityBoundingSet", UNIT_SECTION_SERVICE, "CapabilityBoundingSet", VERB_CLASS_UNIMPLEMENTED);
    expect_class("User", UNIT_SECTION_SERVICE, "User", VERB_CLASS_OK);
    expect_class("EnvironmentFile", UNIT_SECTION_SERVICE, "EnvironmentFile", VERB_CLASS_OK);
    expect_class("RuntimeDirectoryMode", UNIT_SECTION_SERVICE, "RuntimeDirectoryMode", VERB_CLASS_OK);
    expect_class("ExecCondition", UNIT_SECTION_SERVICE, "ExecCondition", VERB_CLASS_OK);
    expect_class("OnCalendar", UNIT_SECTION_TIMER, "OnCalendar", VERB_CLASS_UNIMPLEMENTED);
    expect_class("Condition prefix", UNIT_SECTION_UNIT, "ConditionPathExists", VERB_CLASS_UNIMPLEMENTED);
    expect_class("Assert prefix", UNIT_SECTION_UNIT, "AssertFileNotEmpty", VERB_CLASS_UNIMPLEMENTED);

    /* Misplaced, unknown, vendor-extension and section-less keys. */
    expect_class("wrong section", UNIT_SECTION_SERVICE, "StartLimitBurst", VERB_CLASS_WRONG_SECTION);
    expect_msg_contains("wrong section msg", UNIT_SECTION_SERVICE, "StartLimitBurst", "[Unit]");
    expect_class("unknown key", UNIT_SECTION_SERVICE, "Frobnicate", VERB_CLASS_UNKNOWN);
    expect_class("X- extension", UNIT_SECTION_SERVICE, "X-Anything", VERB_CLASS_OK);
    expect_class("no section", UNIT_SECTION_NONE, "ExecStart", VERB_CLASS_NO_SECTION);
    expect_class("unknown section", UNIT_SECTION_UNKNOWN, "ExecStart", VERB_CLASS_NO_SECTION);
    expect_class("null key", UNIT_SECTION_SERVICE, NULL, VERB_CLASS_OK);

    /*
     * The table must not drift from the parser: every key the loader really
     * stores has to be marked IMPLEMENTED or PARSED_ONLY, never UNIMPLEMENTED
     * or unknown. Build a unit file using each key and check it is silent or
     * "parsed-only" (never "not implemented"/"unknown").
     */
    static const struct { UnitSection section; const char *key; } parsed[] = {
        { UNIT_SECTION_UNIT, "After" }, { UNIT_SECTION_UNIT, "Description" },
        { UNIT_SECTION_UNIT, "Documentation" }, { UNIT_SECTION_UNIT, "PartOf" },
        { UNIT_SECTION_UNIT, "Requires" }, { UNIT_SECTION_UNIT, "Wants" },
        { UNIT_SECTION_UNIT, "Before" }, { UNIT_SECTION_UNIT, "StartLimitBurst" },
        { UNIT_SECTION_UNIT, "StartLimitIntervalSec" },
        { UNIT_SECTION_SERVICE, "AmbientCapabilities" }, { UNIT_SECTION_SERVICE, "BusName" },
        { UNIT_SECTION_SERVICE, "Environment" }, { UNIT_SECTION_SERVICE, "ExecReload" },
        { UNIT_SECTION_SERVICE, "ExecStart" }, { UNIT_SECTION_SERVICE, "ExecStartPost" },
        { UNIT_SECTION_SERVICE, "ExecStartPre" }, { UNIT_SECTION_SERVICE, "ExecStop" },
        { UNIT_SECTION_SERVICE, "ExecStopPost" }, { UNIT_SECTION_SERVICE, "TimeoutStartSec" },
        { UNIT_SECTION_SERVICE, "TimeoutSec" },
        { UNIT_SECTION_SERVICE, "KillMode" }, { UNIT_SECTION_SERVICE, "MemoryDenyWriteExecute" },
        { UNIT_SECTION_SERVICE, "NoNewPrivileges" }, { UNIT_SECTION_SERVICE, "Restart" },
        { UNIT_SECTION_SERVICE, "RestartForceExitStatus" }, { UNIT_SECTION_SERVICE, "RestartSec" },
        { UNIT_SECTION_SERVICE, "Slice" }, { UNIT_SECTION_SERVICE, "Socket" },
        { UNIT_SECTION_SERVICE, "SuccessExitStatus" }, { UNIT_SECTION_SERVICE, "SystemCallArchitectures" },
        { UNIT_SECTION_SERVICE, "TimeoutStopSec" }, { UNIT_SECTION_SERVICE, "Type" },
        { UNIT_SECTION_SERVICE, "NotifyAccess" }, { UNIT_SECTION_SERVICE, "Sandbox" },
        { UNIT_SECTION_SOCKET, "Accept" }, { UNIT_SECTION_SOCKET, "DirectoryMode" },
        { UNIT_SECTION_SOCKET, "ExecStartPost" }, { UNIT_SECTION_SOCKET, "FileDescriptorName" },
        { UNIT_SECTION_SOCKET, "ListenStream" }, { UNIT_SECTION_SOCKET, "Service" },
        { UNIT_SECTION_SOCKET, "SocketMode" },
        { UNIT_SECTION_INSTALL, "WantedBy" }, { UNIT_SECTION_INSTALL, "RequiredBy" },
        { UNIT_SECTION_TIMER, "OnBootSec" }, { UNIT_SECTION_TIMER, "OnUnitActiveSec" },
        { UNIT_SECTION_TIMER, "Unit" },
    };

    for (size_t i = 0; i < sizeof(parsed) / sizeof(parsed[0]); i++) {
        char msg[320];
        VerbClass c = unit_verb_classify(parsed[i].section, parsed[i].key, msg, sizeof(msg));
        if (c != VERB_CLASS_OK && c != VERB_CLASS_PARSED_ONLY) {
            fprintf(stderr, "parser/table drift: [%s] %s= is parsed by the loader but classified %d (%s)\n",
                    unit_section_name(parsed[i].section), parsed[i].key, c, msg);
            failures++;
        }
    }

    /* Verbose switch. */
    coreinitd_set_verbose(1);
    if (!coreinitd_verbose()) { fprintf(stderr, "verbose on failed\n"); failures++; }
    coreinitd_set_verbose(0);
    if (coreinitd_verbose()) { fprintf(stderr, "verbose off failed\n"); failures++; }

    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }

    puts("unit_verbs tests passed");
    return 0;
}
