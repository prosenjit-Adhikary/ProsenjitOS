#ifndef PROSENJIT_USER_WINDOW_MANAGER_INPUT_BRIDGE_H
#define PROSENJIT_USER_WINDOW_MANAGER_INPUT_BRIDGE_H

/*
 * Kernel INPUT_READ event adapter for the userspace window-manager service.
 *
 * A trusted seat/input service obtains pros_input_event records through the
 * kernel's permission-checked INPUT_READ syscall, then passes the copied batch
 * here. This module performs no syscall, device I/O, or kernel-memory access.
 * Keep all calls on the same service-owner thread as window_manager_service.
 */
#include <stdint.h>
#include "../../include/abi/input.h"
#include "keymap.h"
#include "window_manager_service.h"

#define PROS_WM_INPUT_BRIDGE_MAGIC 0x50574942u /* PWIB */
#define PROS_WM_INPUT_BRIDGE_MAX_BATCH 32u
#define PROS_WM_INPUT_RAW_KEY_FLAG 0x80000000u

enum pros_wm_input_bridge_result {
    PROS_WM_INPUT_BRIDGE_OK = 0,
    PROS_WM_INPUT_BRIDGE_EINVAL = -1,
    PROS_WM_INPUT_BRIDGE_ESTATE = -2,
    PROS_WM_INPUT_BRIDGE_EBACKEND = -3
};

/*
 * Keyboard event code is printable US-QWERTY ASCII when available. Otherwise
 * PROS_WM_INPUT_RAW_KEY_FLAG is set and the low nine bits contain the Set-1
 * scan code (including E0 in bit 8). Press/release use the same translated code.
 *
 * Pointer event code is a button id (1, 2, 4) on an edge, or the current
 * BUTTON1/BUTTON2/BUTTON3 mask on motion. Delta coordinates preserve RELATIVE.
 */
struct pros_wm_input_bridge {
    uint32_t magic;
    uint32_t pointer_buttons;
    struct pros_wm_service *service;
    struct pros_keymap_state keymap;
    uint32_t translated_key[512];
    uint32_t delivery_failures;
};

int pros_wm_input_bridge_init(
    struct pros_wm_input_bridge *bridge,
    struct pros_wm_service *service);

/*
 * Process a copied kernel input batch. processed_out is mandatory and reports
 * how many raw records were consumed, including the record that caused a
 * synchronous delivery error. A malformed record is not consumed. The caller
 * must retain records after *processed_out when this function returns an
 * error. Delivery failures are counted with saturation in the bridge.
 */
int pros_wm_input_bridge_process_batch(
    struct pros_wm_input_bridge *bridge,
    const struct pros_input_event *events,
    uint32_t count,
    uint32_t *processed_out);

void pros_wm_input_bridge_reset(struct pros_wm_input_bridge *bridge);

#endif
