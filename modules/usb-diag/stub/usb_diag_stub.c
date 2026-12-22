/* SPDX-License-Identifier: GPL-3.0-only
 * Zero-overhead scalar stub linked when the optional `usb-diag` module is
 * disabled (`--disable usb-diag`).
 *
 * Guarantees zero USB PTP ROM hooks (0x407DEA74, 0x407DD4A0, 0x40356A74) and
 * zero USB UI/recording unblock hooks (all 9 sites remain 100% stock Nikon
 * C 3.11) and zero `.hil_lab` usage while resolving the status/housekeeping
 * and HIL entry points referenced by core/runtime/ext_menu, modules/sq-video,
 * modules/lut-3d, modules/filmsim-hdf, and modules/live-photo.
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

void z8_hil_reset_dormant(void) {
}

void z8_hil_worker_step(char active_drv) {
    (void)active_drv;
}

void z8_hil_on_key_decode(const uint8_t *raw_body, uint32_t *decoded_words) {
    (void)raw_body;
    (void)decoded_words;
}

int z8_hil_file_busy(void) {
    return 0;
}

int z8_hil_storage_active(void) {
    return 0;
}
