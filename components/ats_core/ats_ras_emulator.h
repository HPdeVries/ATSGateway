#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ats_input_arbiter.h"
#include "driver/uart.h"
#include "esp_err.h"

/** Initialize the RAS responder after the UART pins are configured. */
esp_err_t ats_ras_emulator_init(uart_port_t uart_num);

/**
 * Handle one received panel block. This may synchronously send a short,
 * captured response for the configured RAS address. Returns true only
 * after successfully sending the normal one-byte 00 response to an idle poll.
 */
bool ats_ras_emulator_process_rx_block(const uint8_t *data, size_t length);

/**
 * Queue one captured ATS keypad code. The code is transmitted only as the
 * response to a subsequent valid poll for the configured RAS address. The
 * poll group selects the RAS; byte two of the 07 response is payload length 1,
 * not the RAS address.
 * Returns false when the responder is unavailable or the queue is full.
 */
bool ats_ras_emulator_queue_key(uint8_t key_code);

/**
 * Queue one key that a wireless secondary panel sent over the authorized
 * operating lease. The caller must already have had it approved by the input
 * arbiter; the lease id and epoch are stored so control that is taken back can
 * withdraw exactly this lease's unsent keys.
 * Returns false when the responder is unavailable or the queue is full, which
 * the caller reports back to the peer as busy.
 */
bool ats_ras_emulator_queue_remote_key(
    const char *peer_id, const uint8_t lease_id[ATS_WIRELESS_ID_SIZE],
    uint64_t epoch, uint64_t action_id, uint8_t key_code, bool sensitive);

/**
 * True when no key of any source is waiting for a poll. This is the same
 * precondition an exclusive automation transaction demands, so the arbiter
 * uses it to tell an idle local lease from someone actually typing.
 */
bool ats_ras_emulator_key_queue_empty(void);

/**
 * Remove every not yet transmitted key of one wireless lease. Local keys,
 * automation keys and keys of a newer lease are left in place and keep their
 * order. Returns how many keys were withdrawn.
 */
size_t ats_ras_emulator_purge_lease(
    const char *peer_id, const uint8_t lease_id[ATS_WIRELESS_ID_SIZE],
    uint64_t epoch);

/**
 * Start an exclusive Home Assistant keypad transaction. Existing local keys
 * must have drained first. Sensitive keys are never included in diagnostics.
 */
bool ats_ras_emulator_begin_remote_transaction(const uint8_t *key_codes,
                                                size_t count);

/** Append the next stage to the active exclusive remote transaction. */
bool ats_ras_emulator_continue_remote_transaction(const uint8_t *key_codes,
                                                   size_t count);

/** Number of remote keys still waiting for a panel poll. */
size_t ats_ras_emulator_remote_keys_pending(void);

/** True while PIN-bearing remote keypad traffic must be hidden from logs. */
bool ats_ras_emulator_sensitive_transaction_active(void);

/** End the exclusive transaction and discard any unsent remote keys. */
void ats_ras_emulator_end_remote_transaction(void);

/** Cumulative touch-key diagnostics; last_sent is zero until the first TX. */
void ats_ras_emulator_get_key_stats(uint32_t *queued, uint32_t *sent,
                                    uint8_t *last_sent);

/** Cumulative transmit counters for the periodic diagnostics. */
void ats_ras_emulator_get_tx_stats(uint32_t *frames, uint32_t *errors);

/**
 * Timing from recognizing a valid poll for this RAS address until its response
 * has completed. Values are cumulative since emulator initialization.
 */
void ats_ras_emulator_get_poll_timing_stats(uint32_t *samples,
                                            uint32_t *minimum_us,
                                            uint32_t *maximum_us,
                                            uint32_t *average_us);
