/* SPDX-License-Identifier: GPL-3.0-only
 * Zero-overhead scalar stub linked when the optional read-only `usb-diag`
 * module is not enabled (default public release builds).
 *
 * Guarantees zero USB PTP ROM hooks (0x407DEA74, 0x407DD4A0, 0x40356A74 remain
 * 100% stock Nikon C 3.11) while resolving the 4 status/housekeeping entry
 * points referenced by core/runtime/ext_menu and modules/live-photo.
 */
#include <stdint.h>

int z8_nf_ptp_active(void) {
    return 0;
}

void z8_nf_ptp_poll(void) {
}

void z8_nf_ptp_quiesce(void) {
}

uint32_t z8_nf_ptp_status_ui(uint32_t *executions_out) {
    if (executions_out) *executions_out = 0u;
    return 0u;
}
