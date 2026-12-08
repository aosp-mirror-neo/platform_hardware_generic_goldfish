// Copyright 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// clang-format off
#include "qemu/osdep.h"
#include "block/snapshot.h"
#include "exec/cpu-common.h"
#include "hw/core/boards.h"
#include "hw/core/cpu.h"
#include "migration/snapshot.h"
#include "qapi/error.h"
#include "qemu/accel.h"
#include "qemu/notify.h"
#include "system/cpus.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "ui/console.h"
#include "ui/input.h"
#include "goldfish/battery/goldfish_battery.h"
// clang-format on

void goldfish_battery_set_prop(int ac, int property, int value) {
    (void)ac;
    (void)property;
    (void)value;
}

void qemu_input_event_send_key_delay(uint32_t delay_ms) {
    (void)delay_ms;
}

void qemu_input_event_send_key_qcode(QemuConsole* src, QKeyCode q, bool down) {
    (void)src;
    (void)q;
    (void)down;
}

QemuConsole* qemu_console_lookup_by_index(unsigned int index) {
    (void)index;
    return NULL;
}

void qemu_register_reset(QEMUResetHandler* func, void* opaque) {
    (void)func;
    (void)opaque;
}

void qemu_unregister_reset(QEMUResetHandler* func, void* opaque) {
    (void)func;
    (void)opaque;
}

VMChangeStateEntry* qemu_add_vm_change_state_handler(VMChangeStateHandler* cb, void* opaque) {
    (void)cb;
    (void)opaque;
    return NULL;
}

void qemu_del_vm_change_state_handler(VMChangeStateEntry* e) {
    (void)e;
}

int cpus_count(void) {
    return 0;
}

CPUState* qemu_get_cpu(int index) {
    (void)index;
    return NULL;
}

void async_run_on_cpu(CPUState* cpu, run_on_cpu_func func, run_on_cpu_data data) {
    (void)cpu;
    (void)func;
    (void)data;
}

const char* machine_current_cpu_type(void) {
    return "stub-cpu";
}

const char* current_accel_name(void) {
    return "stub-accel";
}

const char* error_get_pretty(const Error* err) {
    (void)err;
    return "stub-error";
}

void error_free(Error* err) {
    (void)err;
}

RunState runstate_get(void) {
    return RUN_STATE_DEBUG;
}

int vm_stop(RunState state) {
    (void)state;
    return 0;
}

void vm_start(void) {}

void qemu_system_reset_request(ShutdownCause reason) {
    (void)reason;
}

int vm_shutdown(void) {
    return 0;
}

void qemu_system_shutdown_request(ShutdownCause reason) {
    (void)reason;
}

static Notifier* g_registered_shutdown_notifier = NULL;
static int g_shutdown_notifier_remove_count = 0;

void qemu_register_shutdown_notifier(Notifier* notifier) {
    g_registered_shutdown_notifier = notifier;
}

void notifier_remove(Notifier* notifier) {
    if (notifier != NULL) {
        ++g_shutdown_notifier_remove_count;
        if (notifier == g_registered_shutdown_notifier) {
            g_registered_shutdown_notifier = NULL;
        }
    }
}

void ResetTestShutdownNotifierState(void) {
    g_registered_shutdown_notifier = NULL;
    g_shutdown_notifier_remove_count = 0;
}

bool FireTestShutdownNotifier(void) {
    if (g_registered_shutdown_notifier == NULL || g_registered_shutdown_notifier->notify == NULL) {
        return false;
    }
    g_registered_shutdown_notifier->notify(g_registered_shutdown_notifier, NULL);
    return true;
}

int GetTestShutdownNotifierRemoveCount(void) {
    return g_shutdown_notifier_remove_count;
}

bool save_snapshot(const char* name, bool overwrite, const char* vmstate, bool has_devices,
                   strList* devices, Error** errp) {
    (void)name;
    (void)overwrite;
    (void)vmstate;
    (void)has_devices;
    (void)devices;
    if (errp) {
        *errp = NULL;
    }
    return false;
}

bool load_snapshot(const char* name, const char* vmstate, bool has_devices, strList* devices,
                   Error** errp) {
    (void)name;
    (void)vmstate;
    (void)has_devices;
    (void)devices;
    if (errp) {
        *errp = NULL;
    }
    return false;
}

void load_snapshot_resume(RunState state) {
    (void)state;
}

bool delete_snapshot(const char* name, bool has_devices, strList* devices, Error** errp) {
    (void)name;
    (void)has_devices;
    (void)devices;
    if (errp) {
        *errp = NULL;
    }
    return false;
}

BlockDriverState* bdrv_find_read_only_vmstate_bs(const char* vmstate_bs) {
    (void)vmstate_bs;
    return NULL;
}

BlockDriverState* bdrv_all_find_vmstate_bs(const char* vmstate_bs, bool has_devices,
                                           strList* devices, Error** errp) {
    (void)vmstate_bs;
    (void)has_devices;
    (void)devices;
    if (errp) {
        *errp = NULL;
    }
    return NULL;
}

int bdrv_snapshot_list(BlockDriverState* bs, QEMUSnapshotInfo** psn_info) {
    (void)bs;
    if (psn_info) {
        *psn_info = NULL;
    }
    return 0;
}
