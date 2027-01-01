# Changelog — Flea-Scope Firmware

All notable changes to the firmware are documented here.  

---

## [Unreleased]

### Added
- **Pretrigger capture** for `scope`: the delay may be negative, down to −6400 samples, to
  report samples from before the trigger, e.g. `scope 10 +512 0 -1000`.

### Changed
- **`scope` and `stream` leave the general-purpose pins a0–a8 alone.** Both made them low
  outputs until reset, for scope's loopback test pattern (each pin pulsed after the trigger
  when pin s1 was held low, for a test jig that is not used). The pattern is removed, and
  circuits wired to a0–a8 no longer see them driven low after the first capture.
- **`scope` samples continuously while waiting for the trigger**; before, sampling started at
  the trigger. Trigger events are latched in hardware (comparator `CEVT`, PORTB change
  notification on only the pins that can change the digital condition next) and timestamped
  by DMA from Timer 5 (DMA channels 6 and 7), so none is missed or placed late while the ADC
  copy interrupt runs; the trigger is the first matching recorded sample around the
  timestamp, exact to the sample.
- **Unused peripheral modules are powered down at boot** (PMD: CAN, I2C, SPI, UARTs, PWM,
  unused timers, output compares and op-amps, ...); before, they stayed powered until the
  first `scope`, `stream` or `digital_stream`. Only the power draw before the first capture
  changes.
- **`scope ~` (auto) times out after 200 ms** of core-timer time, instead of after 1,000,000
  polls of the trigger condition.
- **`wave` refuses out-of-range frequencies with `bad frequency`** and leaves the running
  waveform untouched; before, any nonzero frequency up to 10 MHz but outside the shape's range
  (square 10 Hz – 4 MHz, sine/triangle/ekg 2 Hz – 40 kHz) silently stopped the generator.
  `wave <shape> 0` still stops it.
- **`scope` refuses a digital trigger pattern above `0x1ff`** with the caret error; before, it
  accepted up to `0x3ff` and silently dropped b9, so e.g. `scope 10 0x200` fired when all nine
  inputs were low. The mask still accepts up to `0x3ff`, bits above b8 ignored.
- GitLab `test:host` runs on the `gcc:16` image (was `gcc:14`).
- **CI:** the GitHub `build`, `test` and `release` workflows run on `ubuntu-26.04` and
  GitLab's `build:pic32` on `ubuntu:26.04` (Resolute Raccoon), up from 24.04.
- **Host unit tests for the CDC/ACM bulk-IN ring** (`test/unit/test_cdcacm.c`): packet
  ordering, the terminating zero-length packet, waiting for a full ring, wraparound, the
  one-second discard and bus reset, with the usb driver faked. `src/platform/cdcacm.c` is now
  built for the host; host builds are the debug configuration (`SODEBUG` 1, live `assert()`).
- **Host unit tests for the `upgrade` HEX parser** (`test/unit/test_flash_upgrade.c`): record
  validation and its messages, data before the first `:04` record (08f25e6), the program and
  boot flash staging ranges and their translation into the staging half, duplicate addresses,
  the end-of-file checksum quirk and the install/fail decision. `src/platform/flash.c` is
  compiled into the test with the NVM controller simulated and program flash mapped at its
  firmware addresses.
- **Host unit tests for the USB EP0 control transfers** (`test/unit/test_usb.c`): data stages
  split into packets and truncated to wLength, the zero-length packet after a full last packet
  shorter than wLength (0b2bb72) and none at exactly wLength, OUT data stages handed over
  whole, data toggles, SET_ADDRESS taking effect after its status stage, SET_CONFIGURATION and
  bus reset. `src/platform/usb.c` is compiled into the test with the USB controller and its
  buffer descriptors simulated; the test is linked without PIE.
- `usb_isr()` in `src/platform/usb.c` is split into static helpers: `handle_standard_request()`
  (returns early instead of the `XXX_SKIP2_XXX` goto), `handle_get_descriptor()`,
  `handle_ep0_data()` for EP0 data stage packets, `start_control_in()` for the three copies of
  the data1 IN enqueue and `arm_setup_token()` for the two copies of the SETUP re-arm. The
  register writes and their order are unchanged.
- The line editor's `accumulate()` in `src/platform/terminal.c` is split up: `edit_key()` applies
  an editing key, `history_step()` walks the history for Up (-1) and Down (+1),
  `delete_at_cursor()` is shared by Backspace and Delete, and `insert_keys()` inserts printable
  characters. Line editing and its echo are unchanged.

### Fixed
- **USB: the device takes a new control request while one is unfinished.** After a request it
  waited for the host to read the whole reply or the status stage before it could receive the
  next SETUP, so when a host cancelled a control transfer or timed out midway, later control
  requests could go unanswered until a bus reset. A SETUP is now taken at any time during a
  reply or before an IN status stage and replaces the unfinished transfer (USB 2.0 5.5.5,
  8.5.3); a SET_ADDRESS cut off that way does not take effect. A host may also end a reply
  early with the status stage. Covered by `test_setup_during_an_in_data_stage_abandons_it`,
  `test_setup_before_an_in_status_stage_abandons_it` and
  `test_out_status_stage_during_an_in_data_stage_ends_it` in `test/unit/test_usb.c`.
- **USB: the console answers again after the host suspends and resumes the device.** The
  bus going idle (USB suspend) detached the console until the next SET_CONFIGURATION, which a
  host does not send after a resume (the device keeps its configuration, USB 2.0 9.1.1.6). After
  a Linux runtime autosuspend or a system sleep that kept the port powered, commands still ran
  but every echo, reply and prompt was dropped until the device was unplugged or reset.
  Suspend now only stops output until the host sends its next packet, and every later suspend
  without a bus reset stops it again; before, only the first suspend after a reset was noticed,
  and output to a suspended host filled the ring and stalled the firmware for a second. Covered
  by `test_print_after_suspend_and_resume_goes_out` and
  `test_print_after_a_second_suspend_is_dropped` in `test/unit/test_usb.c`.
- **USB: SET_FEATURE(ENDPOINT_HALT) halts the bulk and interrupt endpoints.** USB 2.0 9.4.5
  requires the Halt feature of every bulk and interrupt endpoint, but SET_FEATURE was STALLed
  for all of them, so a host or USB-IF Chapter 9 test halting 0x81, 0x82 or 0x03 got a pipe
  error. In the configured state the endpoint now STALLs every token until
  CLEAR_FEATURE(ENDPOINT_HALT), SET_CONFIGURATION or a bus reset; packets armed before or
  during the halt are kept and go out from DATA0 once it is cleared, and GET_STATUS of the
  endpoint reports the halt. SET_FEATURE of EP0's halt, of another feature or endpoint, or
  before SET_CONFIGURATION(1) is still STALLed. Covered by the
  `test_set_endpoint_halt_*` tests and `test_set_configuration_clears_endpoint_halts` in
  `test/unit/test_usb.c`.
- **USB: GET_CONFIGURATION and GET_INTERFACE follow the device's state.** GET_CONFIGURATION
  always answered 1, also before SET_CONFIGURATION(1), after SET_CONFIGURATION(0) and after a
  bus reset; it now answers 0 when the device is not configured (USB 2.0 9.4.2).
  GET_INTERFACE was STALLed in every state; in the configured state it now answers alternate
  setting 0 for interface 0 or 1, and is still STALLed for any other interface or when the
  device is not configured (USB 2.0 9.4.4), as USB-IF Chapter 9 tests expect. Covered by
  `test_get_configuration_follows_set_configuration`,
  `test_get_interface_of_a_configured_interface_is_alternate_0` and
  `test_get_interface_of_no_interface_or_unconfigured_is_stalled` in `test/unit/test_usb.c`.
- **USB: GET_STATUS is STALLed for a recipient the device does not have.** It answered
  {0, 0} for any recipient, wValue and wIndex, also for interfaces and endpoints the device
  does not have and for the bulk and interrupt endpoints and the interfaces before
  SET_CONFIGURATION(1). It now answers only for the device, an interface of the configuration
  or a bulk or interrupt endpoint once configured, and EP0 in either direction, with wValue 0;
  anything else is a Request Error (USB 2.0 9.4.5). GET_CONFIGURATION is STALLed unless its
  recipient is the device. Both now send no more than wLength, and no data stage for wLength
  0. Covered by `test_get_status_*`, `test_get_configuration_with_wlength_0_has_no_data_stage`
  and the GET_STATUS and GET_CONFIGURATION rows of `test_unsupported_standard_requests_are_stalled`
  in `test/unit/test_usb.c`.
- **`digital_stream` stops with `overrun` instead of sending samples after a gap.** With a
  `us_per_sample` period, a sample whose period ended while a packet was being sent is taken
  late, when the send returns; when the send took longer than another period (the host or the
  USB link not keeping up), the periods in between were never sampled and the following
  samples were sent as if they were next, with nothing in the stream to show it. A host that
  stopped reading for a second also lost packets silently, at any `us_per_sample`. It now stops
  sending after the last valid sample and, after the host's Ctrl-C, prints `overrun` before
  the prompt.
- **`stream` stops with `overrun` instead of sending overwritten samples.** When the host or
  the USB link fell more than the 2560-sample buffer behind (e.g. `stream 2 1 16`, or a host
  that pauses reading), `stream` kept sending buffer slots the ADC had already refilled, as if
  they were the next samples, with nothing in the stream to show it. A host that stopped reading
  for a second lost samples silently at any rate, as the USB console dropped them. It now stops
  sending after the last valid sample the host got, also when the host deconfigures or resets
  the device mid-stream, and, after the host's Ctrl-C, prints `overrun` before the prompt.
- **`stream` no longer lights the red "waiting for trigger" LED (e3).** It shared scope's
  setup, which lights e3, but has no trigger; e3 stayed on for the whole stream. Now only e2
  (capturing) is on, also for the first `stream` after power-up, when `main()` has lit both.
- **Numeric arguments must end at a space or the end of the line.** A number stopped at its
  last digit, so `scope 10+500` (likewise `-` and `~`) ran as `scope 10 +500` instead of
  reporting a syntax error. `parse_const()` in `src/app/commands.c` now rejects a number
  followed by anything else, with the caret after the number.
- **USB: a GET_DESCRIPTOR(STRING) request for index 4 no longer reads past the string table.**
  The index one past the last string descriptor counted as found: the firmware took the byte
  after `cdcacm_string_descriptor[]` as a length and copied that many bytes (up to 255) into
  the 80-byte EP0 buffer, halted on an `assert` in a `SODEBUG=1` build, or answered with stale
  data. It now answers like any other missing index. The table walk is
  `usb_string_descriptor_offset()` in `src/platform/usb-calc.h`, covered by
  `test/unit/test_usb_calc.c`.
- **Line-editing keys after a mid-line insert in the same USB packet edit the line the
  terminal shows.** The rest of the line after inserted text was reprinted only once the whole
  packet was processed (or at Enter), so a Left/Right/Home/End, Backspace/Delete, Ctrl-C/Ctrl-U
  or Up/Down later in the same packet (keys the host buffered while the device was busy, or a
  paste) was drawn against a screen missing that text: ←←`x`→ after `ab` showed `xbab`, and
  Ctrl-U or a history recall left a stray `b` behind. The rest of the line is now reprinted
  before any such key acts on the screen.
- **`echo on x` and `prompt off x` no longer change the setting.** `mode()` stored the new
  value before rejecting the trailing text, so the line reported a syntax error and still
  turned terminal echo or the main prompt on or off. It now checks the whole line first, like
  every other command that reports a syntax error.
- **USB: SET_LINE_CODING changes the line coding only from a 7-byte OUT data stage.**
  The CDC/ACM handler copied 7 bytes whatever it was handed; only debug `assert()`s checked
  the length and direction. With wLength 0 there is no data stage and the buffer is NULL, so
  a release build read address 0; with wLength 1–6 the copy took the rest from a previous
  transfer's bytes in the EP0 buffer, and with the IN direction bit set it took all 7 from
  there; GET_LINE_CODING reported them. Covered by
  `test_set_line_coding_without_data_keeps_the_coding` and
  `test_set_line_coding_shorter_than_a_coding_keeps_the_coding` in `test/unit/test_usb.c` and
  `test_set_line_coding_in_the_in_direction_keeps_the_coding` in `test/unit/test_cdcacm.c`.
- **USB: GET_LINE_CODING replies with no more than the 7-byte line coding, and only to an IN request.**
  The CDC/ACM handler copied 7 bytes into the buffer it was handed and returned the host's
  wLength; only debug `assert()`s checked the length and direction. An OUT request with
  wLength 0 has no data stage and the buffer is NULL, so a release build wrote 7 bytes to
  address 0; an IN request with wLength 8–80 sent the coding followed by a previous transfer's
  bytes from the EP0 buffer. Covered by `test_get_line_coding_without_data_writes_nothing`,
  `test_get_line_coding_longer_than_a_coding_replies_only_the_coding` and
  `test_get_line_coding_shorter_than_a_coding_replies_its_start` in `test/unit/test_usb.c`.
- **USB: standard requests the device does not support are STALLed (a Request Error) instead
  of acknowledged.** SET_FEATURE, SET_DESCRIPTOR, GET_INTERFACE, SET_INTERFACE, SYNCH_FRAME,
  unknown request codes, GET_DESCRIPTOR of a descriptor the device does not have
  (DEVICE_QUALIFIER, OTHER_SPEED_CONFIGURATION, the DEBUG descriptor `lsusb -v` asks for, a
  missing string index), SET_CONFIGURATION of a configuration other than 0 or 1, and
  CLEAR_FEATURE of anything but ENDPOINT_HALT on an endpoint the device has (or with a data
  stage) got a successful status stage in a release build, with a zero-length packet where an
  IN data stage was expected, and halted on an `assert` in a `SODEBUG=1` build. EP0 now STALLs
  the next data or status stage and takes the next SETUP as usual. SET_CONFIGURATION(0) now
  detaches the console as the host deconfigures the device, instead of attaching it (and
  halting a `SODEBUG=1` build). Covered by `test_unsupported_standard_requests_are_stalled`,
  `test_set_configuration_0_detaches_cdcacm` and the other STALL tests in
  `test/unit/test_usb.c`.
- **USB: SET_CONFIGURATION restarts the bulk and interrupt endpoints at DATA0.** Configuring
  the device resets every endpoint's data toggle, the host's too (USB 2.0 9.4.5), but the
  firmware kept its own toggles and the ones in the packets it had armed. After a
  SET_CONFIGURATION(0) and (1), or a repeated SET_CONFIGURATION(1) (libusb/pyusb
  `set_configuration()`), the host's first bulk OUT packet, DATA0, met a DATA1 descriptor and
  was dropped as a duplicate, losing the first command, and pending bulk IN packets went out
  with the old toggles. Covered by `test_set_configuration_restarts_bulk_out_at_data0` and
  `test_set_configuration_again_restarts_bulk_in_at_data0` in `test/unit/test_usb.c`.
- **USB: CLEAR_FEATURE(ENDPOINT_HALT) restarts the packets already armed at DATA0.** Clearing
  an endpoint's halt (libusb `clear_halt()`, pyusb `clear_halt()`, WinUSB `WinUsb_ResetPipe`)
  reset the firmware's own data toggles but not the DATA flag of the bulk packets it had
  already armed, so the host's next bulk OUT packet, DATA0, met a DATA1 descriptor and was
  dropped as a duplicate, and pending bulk IN packets went out with the old toggles; the
  firmware's toggles then no longer matched its descriptors, losing more packets. Covered by
  `test_clear_endpoint_halt_resets_the_endpoints_toggles` and
  `test_clear_endpoint_halt_restarts_bulk_in_at_data0` in `test/unit/test_usb.c`.
- **USB: CLEAR_FEATURE(ENDPOINT_HALT) of an endpoint the device does not have is STALLed.**
  The request checked only the endpoint number in wIndex, not its direction or reserved bits,
  so a halt cleared on bulk OUT 2, bulk IN 3, interrupt OUT 1 or a wIndex such as 0x93 was
  acknowledged and reset the toggles of the real endpoint in the other direction; the next
  packet there could go out or be expected with the wrong toggle and be dropped as a
  duplicate. Only 0x00, 0x80, 0x81, 0x82 and 0x03 are now accepted. Covered by
  `test_clear_endpoint_halt_of_the_wrong_direction_writes_nothing` in `test/unit/test_usb.c`.
- **USB: class and vendor requests are STALLed until the device is configured.** Before
  SET_CONFIGURATION(1), and again after SET_CONFIGURATION(0), CDC requests to interface 0
  were answered: SET_LINE_CODING was acknowledged and replaced the line coding, and
  GET_LINE_CODING, SET_CONTROL_LINE_STATE and SEND_BREAK were answered, although the
  interface does not exist in the address state (USB 2.0 9.4.1). An OUT request's data stage
  is STALLed rather than received. Covered by `test_class_requests_unconfigured_are_stalled`
  in `test/unit/test_usb.c`.
- **USB: CLEAR_FEATURE(ENDPOINT_HALT) of a bulk or interrupt endpoint is STALLed until the
  device is configured.** Before SET_CONFIGURATION(1), and again after SET_CONFIGURATION(0),
  it was acknowledged and reset that endpoint's toggles; in the address state only EP0 is
  accepted now (USB 2.0 9.4.1). Covered by
  `test_clear_endpoint_halt_of_an_endpoint_unconfigured_is_stalled` in `test/unit/test_usb.c`.

### Removed
- The `edit` argument of `terminal_command_ack()` in `src/platform/terminal.c`. It reprinted
  the pending line for StickOS's BASIC `edit` command, which went with the interpreter; every
  caller passed false. The acknowledgement still clears the line and re-arms the endpoint.
- The unused `SPL_SERIAL` and the ZigFlea `SPL_IRQ4` interrupt-level macros in
  `src/platform/util.h`, with their `XXX -- fix all this!!!` comment. `SPL_IRQ4` was only read
  in a redundant disjunct of an `assert()` in `src/platform/terminal.c` (both macros were 4),
  which now checks `SPL_USB` alone.
- Unreachable pin modes in `src/platform/pin.c`: `pin_declare`, `pin_set` and `pin_get` handle
  only digital input and output (every caller passes one of those); the analog, servo,
  frequency and UART branches, the servo-rate and timer-sharing state and the unused
  `pin_type_names`, `pin_qual_names` and `pin_qual_mask` tables are gone. So is the code only
  those branches called: the `pin_uart_*` helpers and their state, `adc_get_value()` and the
  `pin_analog` level loaded from the analog parameter. Digital pin behaviour is unchanged.
- The write-only ADC result and debounce history in `src/platform/adc.c` (`adc_result`,
  `adc_debounce`, `adc_debounce_set`) and the `debouncing` argument of `adc_timer_poll()`;
  nothing read them after `adc_get_value()` went.
- The shared ADC7 scan of AN12–AN19 (pins a1–a8): `adc_initialize()` no longer calibrates,
  enables or configures ADC7 and its GSWTRG scan, and the timer interrupt no longer calls
  `adc_timer_poll()`, which read ADCDATA12–19 into nothing and retriggered the scan every tick.
  `adc_num_channel` and the `ReadADC10` macro go with it. Those pins are digital
  (`ANSELE`/`ANSELG` cleared); the scope and stream captures on dedicated ADC0–4 keep the ADC
  clock and timing setup from `adc_initialize()`.
- `src/platform/adc.c` and `adc.h`: `scope_initialize()` now sets the ADC clock source,
  divider and warm-up count itself, while the ADC is off. Gone with the module are
  `adc_initialize()`'s settings for the unused shared ADC7 (`ADCCON1.SELRES`,
  `ADCCON2.SAMC`, `ADCCON2.ADCDIV`) and its boot-time power-on and reference wait, which
  `scope_initialize()` undid and repeated right after.
- The unused pin qualifiers: `pin_declare`, `pin_set` and `pin_get` lose their `pin_qual`
  argument (every caller passed 0), and with it the inverted, open-drain and debounced paths,
  `enum pin_qual`, `pin_get_digital_debounced()` and the debounce history that
  `pin_timer_poll()` sampled from ports A–G every 4 ms in the timer interrupt, plus the
  `msecs_per_debounce` tick that scheduled it. The timer interrupt no longer reads those ports;
  pin register writes and reads are unchanged.
- The leftover pin metadata in `src/platform/pin.c`/`pin.h`: the `pins[]` name/type-mask table
  (its only reader was an always-true digital-input check in `pin_clear()`), the analog, UART,
  frequency and servo values of `enum pin_type`, `pin_last` and `pin_assignment_names[]`.
  Pin register writes and reads are unchanged.
- Unused StickOS helpers in `src/platform/util.c`/`util.h`: `write32`, `read32`, `write16`,
  `read16`, `read_n_bytes`, `write_n_bytes`, `byteswap` with the `TF_BIG` macro, `tailtrim`,
  `strncat`, `strstr`, `memcmp`, `isalnum`, `isalpha`, `isupper`, `islower`, and the
  `get_sr`/`set_sr` prototypes that had no definition. No behaviour change.
- The unreachable "free-run" result of the `digital_stream` Timer3 setup:
  `ds_timer_config()` in `src/app/fleascope-calc.h` and `setup_timer_digital_stream()` return
  a bool (false: period too large) instead of -1/0/1, without the `us_per_sample <= 0`,
  `bus_mhz > 0` and `t < 2` guards (the caller only arms the timer for `us_per_sample` ≥ 1 and
  the bus clock is 120 MHz). `us_per_sample` 0 or omitted still free-runs. No behaviour change.
- The four ZigFlea/QSPI pin assignments (`pin_assignment_qspi_cs`, `pin_assignment_zigflea_rst`,
  `pin_assignment_zigflea_attn`, `pin_assignment_zigflea_rxtxen`) in `src/platform/pin.h`
  and their defaults in `src/platform/pin.c`. `pin_initialize()` now loads only the heartbeat
  and safemode slots, so a stale ZigFlea pin assignment left in flash by StickOS no longer
  turns that pin into a digital output at boot. The params layout is unchanged: parameter
  words 7–10 stay reserved.
- The StickOS pin-variable leftovers in `src/platform/pin.c`/`pin.h`: the safemode pin
  assignment (nothing has read it since autorun went), `enum pin_assignment` with the
  `pin_assignments[]` table and `pin_assign()` (the heartbeat pin is now `pin_heartbeat`),
  `enum pin_type` with the digital-input branches only `pin_clear()` and the safemode slot
  reached, the `declared[]` bitmap and `pin_clear()` (its reset loop only ran at boot, before
  any pin was declared; the boot pin mapping it set moves into `pin_initialize()`).
  `pin_declare()` and `pin_set()` drop their `pin_type` argument. Pin register writes at boot
  and after are unchanged apart from the stored safemode pin, whose input setup was
  overwritten by `scope_initialize()`; parameter word 6 is now reserved too.

### Fixed
- **Ctrl-C stops a capture when another line came in the same USB packet.** A complete
  line after `scope`, `stream` or `digital_stream` in one packet (e.g. `scope 10 +512\recho off\r`,
  or a pasted pair of lines) became the next command when the capture started, and the device
  stopped receiving from the host: `stream` and `scope` with an edge or level trigger that never
  fired ran until a USB reset. That line is now discarded like everything else sent during a
  capture.
- **A 31-character `hostname` no longer stalls the USB product string.** Its descriptor is
  exactly 64 bytes, one full EP0 packet; the IN data stage never sent the zero-length packet
  that ends a full-packet reply shorter than the host asked for, so the host's string read
  (e.g. Linux, with wLength 255) NAKed until its control timeout. `usb_isr` now sends that
  packet for any EP0 IN data stage ending on a packet boundary.
- **`help about` and `wave` keywords must end at a space or the end of the line.** Keywords
  were matched as prefixes, so `help aboutx` and `help about me` printed the banner and
  `wave square100` started a 100 Hz square wave; they now report a syntax error, as `ver`
  and `echo on x` already did. The caret for `echo onx`/`prompt onx` now points at `onx`.
- **Line-editing keys in one USB packet no longer overrun the echo buffer.** The echo of
  history recalls (Up/Down), Backspace, Ctrl-C/Ctrl-U and typed text was appended to a
  144-byte buffer from the USB interrupt with only debug `assert()`s; keys the host buffered
  while the device was busy (e.g. three Up/Down recalls of 60-character lines) wrote past it
  into the neighbouring variables, and `terminal_poll()` then copied the overlong string into a
  144-byte stack array. When the echo would not fit before the main loop sends it, the device
  now drops it and redraws the whole input line instead, so the terminal shows the line that
  Enter runs.
- **A `hostname` longer than 11 characters is no longer cut short in the USB product string.**
  A string descriptor read of 1 or 2 bytes (the length probe macOS always sends, and Linux
  falls back to) decided whether to substitute the hostname or serial number on a byte the read
  had not copied, so the probe reported the template's length (24 for the product, 52 for the
  serial number) and the host's follow-up read of that many bytes got only the hostname's first
  11 characters. `usb_isr` now decides on the template itself; this also stops a probe of an
  unrelated string from being replaced by the serial number when the previous reply left `#`
  there. Covered by string descriptor tests in `test/unit/test_usb.c`.
- **A class or vendor control request with wLength over 80 no longer overwrites the serial
  port's endpoint state.** `usb_isr` ran the data stage in EP0's 80-byte buffer for as many
  bytes as the host asked: an OUT request of 128 bytes wrote its second packet over the
  interrupt and bulk endpoints that follow it, and an IN request such as
  GET_ENCAPSULATED_RESPONSE with wLength 255 had the callback clear 255 bytes and sent them
  back. An IN reply is now at most 80 bytes; an OUT data stage longer than the buffer is
  received in full, packet by packet into the start of the buffer, and dropped without calling
  the class or vendor handler, so the status stage still runs and EP0 takes the next request.
  Covered by the class and vendor request tests in `test/unit/test_usb.c`.
- **A class or vendor OUT request shorter than a packet is received for no more than its
  wLength.** `usb_isr` armed the first data packet for a full 64 bytes whatever wLength said:
  a host sending 64 bytes for wLength 10 pushed the received count past wLength, the next
  packet was armed with a negative length (a 970-byte count) at 64 bytes into EP0's 80-byte
  buffer, and wrote over the serial port's endpoint state. The first packet is now armed for
  at most wLength, as every later one already was, and a received packet counts for no more
  than it was armed for (a packet, and no more than the rest of wLength), since the controller
  accepts an over-long packet truncated. A host that sends past wLength has the first wLength
  bytes it sent handed to the class or vendor handler, never bytes it did not send.
  Covered by the class and vendor request tests in `test/unit/test_usb.c`.
- **A crash in a branch delay slot blinks its exception code.** The exception handlers blink
  the CP0 Cause register with `led_hex()`, which took it as an `int` and skipped every digit
  below the first nonzero one by a signed comparison. Cause.BD (bit 31), set when the faulting
  instruction is in a branch delay slot, made the value negative, so no digit was shown and the
  LED only inverted every 3 s. `led_hex()` now takes a `uint32` and shows all digits from the
  top one. Covered by `test/unit/test_led.c`.
- **An OUT packet where EP0 waits for a SETUP is dropped, not taken as a forged request.**
  After an OUT data stage, or a request without one such as SET_CONFIGURATION, `usb_isr` still
  counted an OUT packet as data stage input. The host's packet lands in the SETUP descriptor,
  so with wLength already received `usb_isr` called the class or vendor handler again with
  that packet as its request, and armed an IN status stage in place of the next SETUP. An
  OUT now counts as data only while the data stage is short of wLength; otherwise it is
  dropped and the SETUP descriptor armed again. Covered by
  `test_out_packet_in_place_of_a_setup_is_dropped` in `test/unit/test_usb.c`.
- **A bulk OUT packet longer than 64 bytes reaches the serial port as no more than the 64
  bytes it was armed for.** The controller accepts an OUT packet longer than its buffer
  descriptor was armed for and truncates it, and the byte count it writes back for such a
  packet is not documented. `usb_isr` handed that count to cdcacm unchecked, so a host sending
  over the endpoint's 64-byte wMaxPacketSize had the terminal read, and rewrite in place, up to
  1023 bytes from cdcacm's 64-byte receive buffer, taking what follows it as typed input
  (Ctrl-C, commands) and copying past the 64-byte buffer for the rest of a line. A received
  bulk packet now counts for no more than it was armed for, as an EP0 data packet already
  did. Covered by `test_bulk_out_packet_past_packetsize_hands_over_what_was_armed` in
  `test/unit/test_usb.c`.

---

## [4.0.0] — 2026-11-23

### Breaking
- **The StickOS BASIC interpreter is removed.** The firmware is a plain command line
  (`src/app/commands.c`) with `scope`, `stream`, `digital_stream`, `wave`, `ver`, `hostname`,
  `reset`, `upgrade`, `help`, `echo` and `prompt`, replying exactly as before. Hostname and
  other parameters keep their flash locations (`src/platform/params.c`). Everything else BASIC
  (programs, `run`, `list`, flash and pin variables, `connect`/`nodeid`, `uptime`,
  `help <topic>`, autorun) is gone; the welcome banner changed.
- **Probe calibration is no longer stored on the device.** The BASIC flash-variable statements
  hosts used for it — `dim <var>[[n]] as flash`, `print <var>, …`, `[let] <var> = <n>` — now
  get the syntax-error reply; hosts must keep calibration themselves. `upgrade` already erases
  the parameter pages, so calibration stored by earlier firmware is gone after installing this
  one; the first boot after a reflash no longer clears those words to 0. The original web GUI
  is affected: it reads calibration with `print` on connect and takes the error reply
  `  ^ - error` for values, which leaves its x10 calibration at NaN, so with the x10 probe
  setting all its analog captures are rejected; x1 keeps working with its default calibration.
- **`scope -<n>` (magnification) is removed.** It repeated each sample n times on the device;
  the original web GUI uses it for its 2×/5×/10× time bases.
- **`stream` takes arguments and its default output changed:**
  `stream [<ticks> [<averaging> [<bitwidth>]]]` (see [docs/commands.md](docs/commands.md)).
  The defaults (2333 ticks ≈ 51.4 ksps, averaging 1, 16 bits) keep the rate and the
  two-byte little-endian samples, but a plain `stream` now sends one 12-bit reading shifted
  left by 4 instead of the rounded mean of 4 of the 5 interleaved readings: values are 16×
  larger and unaveraged. Samples narrower than 8 bits are packed LSB-first across bytes.
- Removed with BASIC: ZigFlea wireless support, the UART console, the I2C and QSPI drivers,
  the help-text compressor, the STICK_GUEST host build with its golden-output tests and
  `make guest`/`make help`, `code.txt`/`qa.txt` and the BASIC documents in `doc/`.
  `make test` now runs the Unity unit tests only.

### Added
- **Command reference** ([docs/commands.md](docs/commands.md)): every command, its arguments
  and its replies byte for byte.
- **`make test`** runs the host unit tests; GitLab (`test:host`) and GitHub
  (`.github/workflows/test.yml`) both run exactly this. It replaces `test/testcalc.sh` and the
  `calc-tests`/`host-tests` workflows.
- **Unity** (v2.7.0, vendored in `test/unity/`) for host unit tests; the
  `fleascope-calc.h` test moved to `test/unit/test_fleascope_calc.c`.
- **Compile-time checks.** Firmware and test sources (not the vendored Unity) build with a
  strict GCC warning set and `-Werror` (`-Wextra -Wpedantic -Wconversion -Wshadow -Wcast-qual
  -Wcast-align=strict -Wstrict-prototypes -Wmissing-prototypes -Wformat=2`, …); the
  firmware adds GCC's static analyzer (`-fanalyzer`), `-Wframe-larger-than=512` and
  linker `--fatal-warnings`. The firmware's `printf` family has format attributes, so
  every format string is checked. `make lint` runs clang-tidy (`.clang-tidy`, with
  clang's own warnings) and cppcheck on the firmware sources with XC32's headers and
  macros, both pinned PyPI wheels run with `uvx`; both CIs run it after the build.
- **GitHub releases.** When `VERSION` in `src/main.h` changes on `main`, the `release`
  workflow builds and checks the firmware like CI, tags the commit `v<VERSION>` and publishes
  a release with `fleascope-fw-<VERSION>.hex` (plus `.elf`, `.map`, `SHA256SUMS`), the
  version's changelog section and the checksum `ver` reports. `tools/flash-checksum.py`
  computes that checksum from the `.hex` and `.elf`.

### Changed
- **Repository layout**: the firmware sources are in `src/` (`src/app/`, was `cpustick/`;
  `src/platform/`, was `sources/`), the board files in `hardware/` (was `board/`), the
  documents in `docs/` (was `doc/`). `python/scope.py`, `README.png` and `.nojekyll` are
  removed.
- Toolchain moved from XC32 4.35 to XC32 6.00 (GCC 13 base) and
  PIC32MK-GP_DFP 1.8.253 to 1.10.264. The old CI image used an AUR package
  that patched out XC32's license check to get `-O3`. XC32 6.00 provides
  `-O3` without a license, so CI no longer needs a prebuilt Docker image:
  `install-toolchain.sh` installs both from Microchip's official downloads,
  pinned by sha256, and both CI files run it on a stock Ubuntu 24.04.
  `Dockerfile` and the `compile-image` workflow are removed.
- **Build:** the firmware is built with a hand-written root `Makefile` (`make fetch-dfp && make`, output in
  `out/`) instead of the committed MPLAB X generated makefiles. Sources are picked up by wildcard. CI artifacts
  moved from `pic32.X/dist/MK_GPK/production/` to `out/`.
- MPLAB X generated files (`pic32.X/nbproject/Makefile-*.mk`, `pic32.X/.generated_files/`) are no longer committed.
- `main.h` takes `bool` and the fixed-width types from `<stdbool.h>`/`<stdint.h>`/`<stddef.h>`
  instead of hand-written typedefs, so the sources compile as C17 and C23; the firmware
  keeps XC32's default (`gnu17`).
- **MPLAB X:** `pic32.X` is now a prebuilt project that loads `out/pic32.X.production.elf` for
  flashing and debugging. It has no source list to keep in sync, so `make check-mplabx` is removed.
- Only the PIC32MK0512GPK064 is supported: conditionals for the PIC32MK0512MCM064 and
  other parts are removed. Behavior is unchanged; the `.hex` differs only in the source
  line numbers that `ASSERT` embeds.
- **`stream` is about 9× faster:** up to ~1.15 MB/s (USB full speed, 18 packets per 1 ms
  frame) instead of ~120 kB/s. It writes 64-byte chunks instead of one `printf` per byte and
  does no division or calls per sample. The USB serial port sends full 64-byte packets (ending
  a transfer that fills its last packet with a zero-length packet), keeps two IN packets armed
  (ping-pong) and polls for a free buffer instead of sleeping 1 ms. Replies are unchanged.

### Fixed
- **The firmware `.hex` can be installed with `upgrade` again.** Since the switch to XC32 6.00
  and the root `Makefile`, xc32-bin2hex output had data records of 2, 9 and 11 bytes, which
  `upgrade` rejects ("bad count"; it then aborts before writing anything). The build now
  normalizes the file to whole words and checks it (`tools/normalize-hex.py`,
  `tools/check-upgrade-hex.py`), including the configuration words.
- **`scope` with an analog trigger no longer hangs.** Since 2025-09 it stopped the timer
  interrupt before setting up the comparator, whose `delay()` waits on that interrupt, so the
  device stopped responding, Ctrl-C included, until replugged.
- **The device no longer comes up as WinUSB instead of a serial port after `scope` or
  `stream`.** Both drive pin a0 low; at the next reset or `upgrade` the boot check read a0
  before its pull-up had pulled it back up and chose the vendor-class (WinUSB) interface. The
  check now waits 1 ms after enabling the pull-up.
- `stream` stopped sending data after its sample counter overflowed (after ~4 minutes at
  70 ticks, ~2.3 hours at the default), and it ignored Ctrl-C while it was behind with sending.
- `digital_stream`: an `n_samples_per_packet` that does not fit one 63-byte packet overflowed
  a stack buffer; it is now rejected with the maximum in the reply. Periods above ~8.7 ms
  were silently clamped to 8.7 ms; Timer3's prescalers up to 1:256 now reach 139808 µs, and
  longer periods are rejected with that maximum instead of overflowing.
- `scope` with an interval above 31457 programmed a truncated Timer3 period and sampled at a
  rate unrelated to the request; such intervals are now rejected with the maximum.
- `scope` cleared pin e3 (waiting for trigger) only when stopped with Ctrl-C, not when the
  trigger fired.
- USB setup packet fields (`wValue`, `wIndex`, `wLength`) were read as signed 16-bit values,
  so values of 0x8000 and above were negative.
- The command-error caret could write past its buffer for long lines in release builds.
- Stream: with `bitwidth` below the sample's bit count, near-full-scale readings rounded up
  to `1 << bitwidth` and were sent as 0, with the carry bit leaking into the next sample.
  The rounded sample now saturates at `(1 << bitwidth) - 1`.
- `printf` with a conversion the firmware doesn't implement (e.g. `%i`) used a garbage
  length; it now prints nothing for it.
- `memcmp()` returned the wrong sign for byte differences beyond ±127.
- `upgrade`: a data record before the file's first extended address (`:04`) record was
  placed using an uninitialized upper address and could be installed at an arbitrary
  flash address. Such records now count as address 0 and are rejected. Files from the
  build start with a `:04` record and install as before.

### Removed
- Unreferenced legacy build files: `build/Makefile.sourcery`, `cpustick/Makefile.cpustick`,
  `stickos/basic.vcproj`.
- `build.sh`, `build/` (including `build/Makefile.windows`) and the Visual Studio solution,
  the multi-target builds of the original StickOS; the root `Makefile` replaces them. Windows
  users build in WSL.
- `readme.txt` (CodeWarrior/MPLAB 8 project list) and `review.sh` (Cygwin patch review).

---

## [3.1.0] — 2026-06-23

### Added
- **Digital stream command** (`digital_stream 0x<mask> <us_per_sample> <n_samples_per_packet>`):
  streams continuous digital samples over USB as compact binary packets.
  - Samples up to 9 virtual channels (b0–b8), mapped from PORTB pins rb4–rb6,
    rb10–rb15 (same physical-to-virtual mapping as `scope`).
  - Samples are packed LSB-first, lowest virtual channel first, into
    `ceil(n_samples_per_packet × N / 8)` bytes per packet — no inline header.
  - Host chooses `n_samples_per_packet` to balance throughput vs. latency
    (max: `floor(63 × 8 / N)` samples fills one USB FS bulk packet).
  - Uses a timer for accurate per-sample timing; does not require DMA.

---

## [3.0.0] — 2025-08-25

First git-tracked release, picking up where the hand-tracked 2.27k left off.

### Added
- **Analog stream command** (`stream`): continuous ADC capture streamed over USB.
  - Up to 18 Msps using 5× interleaved ADC DMA on ra0, ra1, rb0, rb1, ra11.
  - Configurable sample interval (1–20 000), trigger level/slew, delay samples,
    and magnification (−10×, −5×, −2×, 1×, …).
  - RC10 used as waveform output (CDAC2 or OC11).
  - Data transmitted little-endian.
- **CI pipeline**: GitLab CI build added (`.gitlab-ci.yml`, Dockerfile,
  `build-distrobox.sh`).
- **Wiring diagram**: `fleascope.drawio` added to document board wiring.
- **`wave` promoted from command to statement**: `wave` can now appear anywhere
  a statement is valid (previously command-only); parser and runner updated
  accordingly. Tests added to `test/basic3.sh`.
- `Versions` file added to track the hand-release history.

### Changed
- Fleascope code split into HAL (`fleascope-hal.c/.h`) and per-feature command
  files (`scope-command.c/.h`, `stream-command.c/.h`) for better readability.
- XC32 compiler parameters tuned.
- Digital stream no longer uses DMA channels (timer-only path is sufficient).
- Chunked USB sending reverted; little-endian wire encoding retained.

### Fixed
- Stream: double-increment of sample index.
- Stream: redundant `\n` removed from packet output.
- Stream: reset-once semantics — hardware state reset only once per command
  invocation, not per packet.
- Stream: integer rounding applied to sample-interval calculation.

---

## [2.27k] — July 2024

*(No detailed change notes; listed in `Versions` file.)*

---

## [2.27j] — May 2024 — checksum `0x39ca`

### Fixed
- **Bug #5**: Some Samsung phones claim Flea-Scope via the serial driver but do
  not expose Web Serial, leaving the device inaccessible. Addressed in USB
  descriptor / enumeration path.

### Added
- USB serial number embedded in device descriptor.

### Notes
- **Do not use pin a0 during boot** except to force a non-CDC/ACM USB endpoint.

---

## [2.27h] — January 2024 — checksum `0x990f`

### Fixed
- **Bug #2**: UART read/write of a BASIC array variable garbled or duplicated
  data.
- **Bug #3**: Weak pull-up resistors (7 kΩ–22 kΩ) were enabled by default on
  logic-analyzer inputs, interfering with I²C bus signals.

### Board
- Experimental QFP board revision (unintentional solder paste under QFP pad —
  see 2.27i board errata).

---

## [2.27g] — January 2024 — checksum `0x7c8e` — **production release**

### Changed
- Release preparation and final QA pass.

### Board
- Elecrow layout: BNC and USB connector positions updated (USB change later
  reverted on subsequent board spins).

---

## [2.27f] — January 2024 — checksum `0x55c1`

### Added
- `ver` command: prints firmware version string and flash checksum
  (e.g. `2.27f (checksum 0x55c1)`).

### Board
- Minewing production run with ENIG surface finish and adjusted pad spacing.

---

## [2.27e] — January 2024 — checksum `0x2a37`

### Fixed
- Pull-ups disabled on analog pins a0–a8; the enabled pull-ups were
  incompatible with ADC scanning and produced incorrect readings.

---

## [2.27d] — December 2023 — checksum `0x423c`

### Changed
- ADC switched from 10-bit to **12-bit** conversion mode.
- Flash calibration reference values scaled up by 4× to match the new ADC
  resolution.

---

## [2.27c] — November 2023 — checksum `0x50c0`

### Fixed
- JTAG controller was stealing pin E3/TDO after a flash upgrade, corrupting
  subsequent GPIO use of that pin.

---

## [2.27b] — November 2023 — checksum `0x45bf`

### Fixed
- Flash upgrade procedure (previously unreliable).

### Added
- UART pin variables: pins can now be declared as `uart input` / `uart output`
  in BASIC `dim` statements.

---

## [2.27a] — November 2023 — checksum `0x4eec`

### Added
- Flash checksum computed on boot and exposed via the `ver` command (landed
  fully in 2.27f, infrastructure added here).

---

## [2.27] — initial release — checksum `0x0`

First firmware release for the Flea-Scope hardware (PIC32MK0512GPK064 /
PIC32MK0512MCM064). Implements the StickOS BASIC interpreter over USB CDC/ACM,
analog oscilloscope capture (`scope` command), and basic GPIO/UART/I²C/SPI/PWM
pin control.
