#include "android/cmdline_option.h"

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#include <algorithm>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include "absl/base/no_destructor.h"
#include "absl/log/log.h"

#include "android/base/system.h"
#include "android/utils/misc.h"
#include "host-common/constants.h"

const AndroidOptions* android_cmd_line_options = nullptr;
const char* android_cmd_line = nullptr;

#define VERBOSE_TAG(x, y) {#x, VERBOSE_##x, y},
static const struct {
    const char* name;
    int flag;
    const char* text;
} kDebugTags[] = {  // VERBOSE_TAG_LIST
    {nullptr, 0, nullptr}};

void ParseEnvDebugTags(void);

enum {
    OPTION_IS_FLAG = 0,
    OPTION_IS_PARAM,
    OPTION_IS_LIST,
    OPTION_IS_OBSOLETE_FLAG,
    OPTION_IS_OBSOLETE_PARAM,
};

typedef struct {
    const char* name;
    int var_offset;
    int var_type;
    int var_is_config;
} OptionInfo;

#define OPTION(_name, _type, _config) {#_name, offsetof(AndroidOptions, _name), _type, _config},
#define OBSOLETE_OPTION(_name, _type) {#_name, 0, _type, 0},

static const OptionInfo kOptionKeys[] = {
#define OPT_FLAG(_name, _descr) OPTION(_name, OPTION_IS_FLAG, 0)
#define OPT_PARAM(_name, _template, _descr) OPTION(_name, OPTION_IS_PARAM, 0)
#define OPT_LIST(_name, _template, _descr) OPTION(_name, OPTION_IS_LIST, 0)
#define CFG_FLAG(_name, _descr) OPTION(_name, OPTION_IS_FLAG, 1)
#define CFG_PARAM(_name, _template, _descr) OPTION(_name, OPTION_IS_PARAM, 1)
#define OPT_FLAG_OBSOLETE(_name) OBSOLETE_OPTION(_name, OPTION_IS_OBSOLETE_FLAG)
#define OPT_PARAM_OBSOLETE(_name, _template) OBSOLETE_OPTION(_name, OPTION_IS_OBSOLETE_PARAM)
#include "android/cmdline_options.h"
    {nullptr, 0, 0, 0}};

// Warnings found while parsing, logged later by android_log_parse_warnings().
static std::vector<std::string>& ParseWarnings() {
    static absl::NoDestructor<std::vector<std::string>> warnings;
    return *warnings;
}

static std::string& LastParseError() {
    static absl::NoDestructor<std::string> error;
    return *error;
}

static bool ParseBoolFlagValue(const char* value, int* out) {
    if (!strcmp(value, "true") || !strcmp(value, "1")) {
        *out = 1;
        return true;
    }
    if (!strcmp(value, "false") || !strcmp(value, "0")) {
        *out = 0;
        return true;
    }
    return false;
}

int android_parse_options(int* pargc, char*** pargv, AndroidOptions* opt) {
    int nargs = *pargc - 1;
    char** aread = *pargv + 1;
    char** awrite = aread;

    LastParseError().clear();
    memset(opt, 0, sizeof *opt);

    while (nargs > 0) {
        const char* arg;
        char arg2_tab[64], *arg2 = arg2_tab;

        /* process @<name> as a special exception meaning
         * '-avd <name>'
         */
        if (aread[0][0] == '@') {
            free(opt->avd);
            opt->avd = strdup(aread[0] + 1);
            nargs--;
            aread++;
            continue;
        }

        /* anything that isn't an option past this points
         * exits the loop
         */
        if (aread[0][0] != '-') {
            break;
        }

        arg = aread[0] + 1;

        const char* eq = strchr(arg, '=');
        size_t name_len = eq ? static_cast<size_t>(eq - arg) : strlen(arg);

        /* an option cannot contain an underscore */
        if (memchr(arg, '_', name_len) != nullptr) {
            break;
        }

        nargs--;
        aread++;

        /* for backwards compatibility with previous versions */
        if (!strcmp(arg, "verbose")) {
            opt->verbose = 1;
            arg = "debug-init";
            name_len = strlen(arg);
        }

        /* NOTE: variable tables map option names to values
         * (e.g. field offsets into the AndroidOptions structure).
         *
         * however, the names stored in the table used underscores
         * instead of dashes. this means that the command-line option
         * '-foo-bar' will be associated to the name 'foo_bar' in
         * this table, and will point to the field 'foo_bar' or
         * AndroidOptions.
         *
         * as such, before comparing the current option to the
         * content of the table, we're going to translate dashes
         * into underscores.
         */
        arg2 = arg2_tab;
        buffer_translate_char_with_len(arg2_tab, sizeof(arg2_tab), arg, name_len, '-', '_');

        /* look into our table of options
         *
         */
        {
            const OptionInfo* oo = kOptionKeys;

            for (; oo->name; oo++) {
                if (!strcmp(oo->name, arg2)) {
                    int flag_val = 1;
                    if (eq != nullptr) {
                        if ((oo->var_type != OPTION_IS_FLAG &&
                             oo->var_type != OPTION_IS_OBSOLETE_FLAG) ||
                            !ParseBoolFlagValue(eq + 1, &flag_val)) {
                            oo = nullptr;
                            break;
                        }
                    }

                    if (oo->var_type == OPTION_IS_OBSOLETE_FLAG ||
                        oo->var_type == OPTION_IS_OBSOLETE_PARAM) {
                        // Accepted for backward compatibility, but ignored.
                        ParseWarnings().push_back(std::string("option -") +
                                                  std::string(arg, name_len) +
                                                  " obsolete, ignored");
                        if (oo->var_type == OPTION_IS_OBSOLETE_PARAM && nargs > 0) {
                            nargs--;
                            aread++;
                        }
                        break;
                    }

                    void* field = reinterpret_cast<char*>(opt) + oo->var_offset;

                    if (oo->var_type != OPTION_IS_FLAG) {
                        /* parameter/list option */
                        if (!strcmp(oo->name, "snapshot") &&
                            (nargs == 0 || aread[0][0] == '-' || aread[0][0] == '@')) {
                            char** dst = static_cast<char**>(field);
                            free(*dst);
                            *dst = strdup("default_boot");
                            LOG(WARNING) << "-snapshot is not followed by a parameter, "
                                            "defaulting to 'default_boot'";
                            break;
                        }

                        if (nargs == 0) {
                            LastParseError() = std::string("-") + arg +
                                               " must be followed by parameter (see -help-" + arg +
                                               ")";
                            LOG(ERROR) << LastParseError();
                            android_free_options(opt);
                            return -1;
                        }
                        nargs--;

                        if (oo->var_type == OPTION_IS_PARAM) {
                            char** dst = static_cast<char**>(field);
                            free(*dst);
                            *dst = strdup(*aread++);
                        } else if (oo->var_type == OPTION_IS_LIST) {
                            ParamList** head = static_cast<ParamList**>(field);
                            ParamList* pl = new ParamList{};
                            /* note: store list items in reverse order here
                             *       the list is reversed later in this function.
                             */
                            pl->param = strdup(*aread++);
                            pl->next = *head;
                            *head = pl;
                        }
                    } else {
                        /* flag option */
                        (static_cast<int*>(field))[0] = flag_val;
                    }
                    break;
                }
            }

            if (oo == nullptr || oo->name == nullptr) { /* unknown option ? */
                /* special handing for -debug <tags> and -debug-<tags> */
                if (oo != nullptr && eq == nullptr) {
                    if (!strcmp(arg, "debug")) {
                        if (nargs == 0) {
                            LastParseError() =
                                    "-debug must be followed by tags (see -help-verbose)";
                            LOG(ERROR) << LastParseError();
                            android_free_options(opt);
                            return -1;
                        }
                        nargs--;
                        android_parse_debug_tags_option(*aread++, /*parse_as_suffix*/ false);
                        continue;
                    } else if (!strncmp(arg, "debug-", sizeof("debug-") - 1)) {
                        // For a "-debug-<tag>" option we only allow a single tag,
                        // otherwise it may look strange to someone.
                        android_parse_debug_tags_option(arg + sizeof("debug-") - 1,
                                                        /*parse_as_suffix*/ true);
                        continue;
                    }
                }

                nargs++;
                aread--;
                break;
            }
        }
    }

    /* copy remaining parameters, if any, to command line */
    *pargc = nargs + 1;

    while (nargs > 0) {
        awrite[0] = aread[0];
        awrite++;
        aread++;
        nargs--;
    }

    awrite[0] = nullptr;

    /* reverse any parameter list before exit.
     */
    {
        const OptionInfo* oo = kOptionKeys;

        for (; oo->name; oo++) {
            if (oo->var_type == OPTION_IS_LIST) {
                ParamList** head = reinterpret_cast<ParamList**>(reinterpret_cast<char*>(opt) +
                                                                 oo->var_offset);
                ParamList* prev = nullptr;
                ParamList* cur = *head;

                while (cur != nullptr) {
                    ParamList* next = cur->next;
                    cur->next = prev;
                    prev = cur;
                    cur = next;
                }
                *head = prev;
            }
        }
    }

    return 0;
}

std::string android_last_parse_error() {
    return LastParseError();
}

std::string android_describe_unparsed_option(const char* arg) {
    if (arg[0] == '-') {
        const char* name = arg + 1;
        const char* eq = strchr(name, '=');
        const size_t name_len = eq ? static_cast<size_t>(eq - name) : 0;
        if (eq != nullptr && memchr(name, '_', name_len) == nullptr) {
            char key[64];
            buffer_translate_char_with_len(key, sizeof(key), name, name_len, '-', '_');
            for (const OptionInfo* oo = kOptionKeys; oo->name; oo++) {
                if (strcmp(oo->name, key) != 0) {
                    continue;
                }
                const std::string option = "-" + std::string(name, name_len);
                if (oo->var_type == OPTION_IS_FLAG || oo->var_type == OPTION_IS_OBSOLETE_FLAG) {
                    return "invalid value '" + std::string(eq + 1) + "' for option " + option +
                           " (expected true, false, 1 or 0)";
                }
                return "option " + option + " does not accept '=<value>', use '" + option +
                       " <value>' instead";
            }
        }
    }
    return "unknown option: " + std::string(arg) +
           " (please use -help for a list of valid options)";
}

void android_free_options(AndroidOptions* opt) {
    if (opt == nullptr) {
        return;
    }
    auto free_param = [](char*& p) {
        free(p);
        p = nullptr;
    };
    auto free_list = [](ParamList*& head) {
        while (head != nullptr) {
            ParamList* next = head->next;
            free(head->param);
            delete head;
            head = next;
        }
    };
#define OPT_LIST(n, t, d) free_list(opt->n);
#define OPT_PARAM(n, t, d) free_param(opt->n);
#define OPT_FLAG(n, d)
#include "android/cmdline_options.h"
#undef OPT_LIST
#undef OPT_PARAM
#undef OPT_FLAG
}

void android_log_parse_warnings(void) {
    for (const std::string& warning : ParseWarnings()) {
        LOG(WARNING) << warning;
    }
    ParseWarnings().clear();
}

/* special handling of -debug option and tags */
#define ENV_DEBUG "ANDROID_DEBUG"

// Checks if a character range [tagStart, tagEnd) represents a debug tag |to|.
// |tagStart| to |tagEnd| is assumed to be a substring of a zero-terminated C
//  string, with no \0 characters in the middle.
static bool IsTagEqual(const char* tag_start, const char* tag_end, const char* to) {
    const size_t tag_len = tag_end - tag_start;
    if (strncmp(to, tag_start, tag_len)) {
        return false;
    }

    // Can't do this before the strncmp() call as |to| might be not long enough.
    if (to[tag_len] != 0) {
        return false;
    }
    return true;
}

bool android_parse_debug_tags_option(const char* opt, bool parse_as_suffix) {
    LOG(WARNING) << "debug tags have been deprecated, use -vmodule instead";
    if (opt == nullptr) return false;

    bool result = false;
    const char* x = opt;
    while (*x) {
        const char* y = parse_as_suffix ? (x + strlen(x)) : strchr(x, ',');
        if (y == nullptr) y = x + strlen(x);

        if (y > x + 1) {
            int remove = 0;
            const char* x0 = x;  // in case we need to print it out

            if (!parse_as_suffix && x[0] == '-') {
                remove = 1;
                x += 1;
            } else if (!strncmp(x, "no-", 3)) {
                remove = 1;
                x += 3;
            }

            if (IsTagEqual(x, y, "all")) {
                result = true;
                if (remove) {
                    // base_disable_verbose_logs();
                    // set_verbosity_mask(0);
                } else {
                    // base_enable_verbose_logs();
                    // set_verbosity_mask(~0);
                }
            } else {
                char temp[32];
                buffer_translate_char_with_len(temp, sizeof temp, x, y - x, '-', '_');

                int nn;
                uint64_t mask = 0;
                for (nn = 0; kDebugTags[nn].name != nullptr; nn++) {
                    if (IsTagEqual(temp, temp + (y - x), kDebugTags[nn].name)) {
                        mask |= (1ULL << kDebugTags[nn].flag);
                        break;
                    }
                }

                if (mask == 0) {
                    VLOG(1) << "ignoring unknown debug item '" << std::string_view(x0, y - x0)
                            << "'";
                } else {
                    result = true;
                    // if (remove)
                    //     set_verbosity_mask(get_verbosity_mask() & ~mask);
                    // else
                    //     set_verbosity_mask(get_verbosity_mask() | mask);
                }
            }
        }
        // Skip the comma, but don't jump over the terminating zero.
        x = *y ? y + 1 : y;
    }

    return result;
}

void ParseEnvDebugTags(void) {
    std::string env = android::base::System::Get()->EnvGet(ENV_DEBUG);
    if (!env.empty()) {
        android_parse_debug_tags_option(env.c_str(), /*parse_as_suffix*/ false);
    }
}

bool android_validate_ports(int console_port, int adb_port) {
    bool result = true;

    int lower_bound = ANDROID_CONSOLE_BASEPORT + 1;
    int upper_bound = lower_bound + (MAX_ANDROID_EMULATORS - 1) * 2 + 1;
    if (adb_port < lower_bound || adb_port > upper_bound) {
        LOG(WARNING)
                << "Requested adb port (" << adb_port << ") is outside the recommended range ["
                << lower_bound << "," << upper_bound
                << "]. ADB may not function properly for the emulator. See -help-port for details.";
        result = false;
    } else if (adb_port % 2 == 0) {
        LOG(WARNING) << "Requested adb port (" << adb_port
                     << ") is an even number. ADB may not "
                        "function properly for the emulator. See -help-port for "
                        "details.";
        result = false;
    }

    return result;
}

bool android_parse_port_option(const char* port_string, int* console_port, int* adb_port) {
    if (port_string == nullptr) {
        return false;
    }

    char* end;
    errno = 0;
    int port = strtol(port_string, &end, 0);
    if (end == nullptr || *end || errno || port < 1 || port > UINT16_MAX) {
        LOG(ERROR) << "option -port must be followed by an integer. '" << port_string
                   << "' is not a valid input.";
        return false;
    }

    *console_port = port;
    *adb_port = *console_port + 1;
    VLOG(1) << "Requested console port " << *console_port << ": Inferring adb port " << *adb_port;
    return true;
}

bool android_parse_ports_option(const char* ports_string, int* console_port, int* adb_port) {
    if (ports_string == nullptr) {
        return false;
    }

    char* comma_location;
    char* end;
    int first_port = strtol(ports_string, &comma_location, 0);
    if (comma_location == nullptr || *comma_location != ',' || first_port < 1 ||
        first_port > UINT16_MAX) {
        LOG(ERROR) << "Failed to parse option: |" << ports_string
                   << "|. (Could not parse first port). See -help-ports.";
        return false;
    }

    int second_port = strtol(comma_location + 1, &end, 0);
    if (end == nullptr || *end || second_port < 1 || second_port > UINT16_MAX) {
        LOG(ERROR) << "Failed to parse option: |" << ports_string
                   << "|. (Could not parse second port). See -help-ports.";
        return false;
    }
    if (first_port == second_port) {
        LOG(ERROR) << "Failed to parse option: |" << ports_string
                   << "|. (Both ports are identical). See -help-ports.";
        return false;
    }

    *console_port = first_port;
    *adb_port = second_port;
    return true;
}

bool modem_simulator_parse_port_option(const char* port_string, int* modem_simulator_port) {
    if (port_string == nullptr) {
        return false;
    }

    char* end;
    errno = 0;
    int port = strtol(port_string, &end, 0);
    if (end == nullptr || *end || errno || port < 1 || port > UINT16_MAX) {
        LOG(ERROR) << "option -modem_simulator_port must be followed by an integer. '"
                   << port_string << "' is not a valid input.";
        return false;
    }

    *modem_simulator_port = port;
    VLOG(1) << "Requested modem simulator port " << *modem_simulator_port;
    return true;
}

static const char* const kUserModeNetworkingOpts[] = {
    "ipv4",      "ipv6",         "dhcpstart", "host",        "net",           "restrict",
    "ipv6-host", "ipv6-net",     "hostname",  "tftp",        "bootfile",      "hostfwd",
    "guestfwd",  "ipv6-hostfwd", "ipv6-dns",  "ipv6-prefix", "ipv6-prefixlen"};

// Check if the option is defined in kUserModeNetworkingOpts.
bool android_validate_user_mode_networking_option(const char* opt) {
    std::stringstream ss(opt);
    std::string line;
    while (std::getline(ss, line, ',')) {
        std::string::size_type n = line.find("=");
        if (n == std::string::npos || n == line.size() - 1) {
            LOG(WARNING) << "user mode networking option " << opt << " is invalid.";
            return false;
        }
        std::string config = line.substr(0, n);
        auto end = kUserModeNetworkingOpts + std::size(kUserModeNetworkingOpts);
        if (!std::any_of(kUserModeNetworkingOpts, end,
                         [&config](const char* opt) { return strcmp(config.c_str(), opt) == 0; })) {
            LOG(WARNING) << "user mode networking option " << config << " is not allowed.";
            return false;
        }
    }
    return true;
}
