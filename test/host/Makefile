CC ?= cc
CFLAGS ?= -std=c11 -Wall -Wextra -Werror -g
# Probed rather than hardcoded: ASAN cannot start on every host, and a
# fuzz run that hangs before main() looks exactly like a slow one. See
# sanitizer_flags.sh. Recursive on purpose, so that make test and make
# clean never pay for the probe.
SANITIZER_CFLAGS ?= $(shell sh sanitizer_flags.sh "$(CC)")
FUZZ_ITERATIONS ?= 250000
OTA_DIR := ../../components/ats_core
GW_DIR := ../../main

TESTS := test_ats_protocol test_ats_state \
         test_ats_panel_state test_ats_wireless_protocol test_ats_pairing \
         test_ats_wireless_master test_ats_wireless_slave
TESTS += test_ats_wireless_discovery
TESTS += test_ats_wireless_pairing
TESTS += test_ats_input_arbiter
TESTS += test_ats_lcd_emulator
TESTS += test_gw_setup_policy
TESTS += test_gw_auth
TESTS += test_gw_api_util
TESTS += test_gw_dns
TESTS += test_gw_firmware_image
TESTS += test_bus_capture_ring
TESTS += test_ats_hostname
TESTS += test_ats_keypad_text
TESTS += test_ats_area_sequence

.PHONY: test fuzz clean

test: $(TESTS)
	@status=0; for binary in $(TESTS); do ./$$binary || status=1; done; exit $$status

test_ats_protocol: test_ats_protocol.c $(OTA_DIR)/ats_protocol.c
	$(CC) $(CFLAGS) -I$(OTA_DIR) -I. -o $@ $^

test_ats_state: test_ats_state.c $(OTA_DIR)/ats_state.c
	$(CC) $(CFLAGS) -I$(OTA_DIR) -I. -o $@ $^

test_ats_panel_state: test_ats_panel_state.c $(OTA_DIR)/ats_panel_state.c \
                      $(OTA_DIR)/ats_state.c
	$(CC) $(CFLAGS) -I$(OTA_DIR) -I. -o $@ $^

test_ats_wireless_protocol: test_ats_wireless_protocol.c \
                            $(OTA_DIR)/ats_wireless_protocol.c
	$(CC) $(CFLAGS) -I$(OTA_DIR) -I. -o $@ $^

test_ats_pairing: test_ats_pairing.c $(OTA_DIR)/ats_pairing.c
	$(CC) $(CFLAGS) -I$(OTA_DIR) -I. -o $@ $^

test_ats_wireless_master: test_ats_wireless_master.c \
                          $(OTA_DIR)/ats_wireless_master.c
	$(CC) $(CFLAGS) -I$(OTA_DIR) -I. -o $@ $^

test_ats_wireless_slave: test_ats_wireless_slave.c \
                         $(OTA_DIR)/ats_wireless_slave.c \
                         $(OTA_DIR)/ats_wireless_protocol.c \
                         $(OTA_DIR)/ats_panel_state.c \
                         $(OTA_DIR)/ats_state.c
	$(CC) $(CFLAGS) -I$(OTA_DIR) -I. -o $@ $^

test_ats_wireless_discovery: test_ats_wireless_discovery.c \
                             $(OTA_DIR)/ats_wireless_discovery.c
	$(CC) $(CFLAGS) -I$(OTA_DIR) -I. -o $@ $^

test_ats_wireless_pairing: test_ats_wireless_pairing.c \
                           $(OTA_DIR)/ats_wireless_pairing.c
	$(CC) $(CFLAGS) -I$(OTA_DIR) -I. -o $@ $^

test_ats_input_arbiter: test_ats_input_arbiter.c \
                        $(OTA_DIR)/ats_input_arbiter.c
	$(CC) $(CFLAGS) -I$(OTA_DIR) -I. -o $@ $^

test_ats_lcd_emulator: test_ats_lcd_emulator.c \
                       $(OTA_DIR)/ats_lcd_emulator.c
	$(CC) $(CFLAGS) -I$(OTA_DIR) -I. -o $@ $^

test_gw_setup_policy: test_gw_setup_policy.c $(GW_DIR)/gw_setup_policy.c
	$(CC) $(CFLAGS) -I$(GW_DIR) -I. -o $@ $^

test_gw_auth: test_gw_auth.c $(GW_DIR)/gw_auth.c
	$(CC) $(CFLAGS) -I$(GW_DIR) -I. -o $@ $^

test_gw_api_util: test_gw_api_util.c $(GW_DIR)/gw_api_util.c
	$(CC) $(CFLAGS) -I$(GW_DIR) -I. -o $@ $^

test_gw_dns: test_gw_dns.c $(GW_DIR)/gw_dns.c
	$(CC) $(CFLAGS) -I$(GW_DIR) -I. -o $@ $^

test_gw_firmware_image: test_gw_firmware_image.c $(GW_DIR)/gw_firmware_image.c
	$(CC) $(CFLAGS) -I$(GW_DIR) -I. -o $@ $^

fuzz_ats_wireless_protocol: fuzz_ats_wireless_protocol.c \
                            $(OTA_DIR)/ats_wireless_protocol.c
	$(CC) $(CFLAGS) $(SANITIZER_CFLAGS) -I$(OTA_DIR) -I. -o $@ $^

fuzz: fuzz_ats_wireless_protocol
	ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 \
	UBSAN_OPTIONS=halt_on_error=1 \
	./fuzz_ats_wireless_protocol $(FUZZ_ITERATIONS)

clean:
	rm -f $(TESTS) fuzz_ats_wireless_protocol
	rm -rf $(addsuffix .dSYM,$(TESTS)) fuzz_ats_wireless_protocol.dSYM

test_bus_capture_ring: test_bus_capture_ring.c $(OTA_DIR)/ats_bus_capture_ring.c
	$(CC) $(CFLAGS) -I$(OTA_DIR) -I. -o $@ $^

test_ats_hostname: test_ats_hostname.c $(OTA_DIR)/ats_hostname.c
	$(CC) $(CFLAGS) -I$(OTA_DIR) -I. -o $@ $^

test_ats_keypad_text: test_ats_keypad_text.c $(OTA_DIR)/ats_keypad_text.c
	$(CC) $(CFLAGS) -I$(OTA_DIR) -I. -o $@ $^

test_ats_area_sequence: test_ats_area_sequence.c $(OTA_DIR)/ats_area_sequence.c
	$(CC) $(CFLAGS) -I$(OTA_DIR) -I. -o $@ $^
