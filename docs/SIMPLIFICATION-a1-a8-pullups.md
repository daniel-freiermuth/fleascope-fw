# Simplification plan: pull-ups on the a1–a8 inputs (RE12–15, RG6–9)

Status: RFC. Nothing here changes code. The decision needs a Flea-Scope on the bench.

## What exists

`src/platform/pin.c` keeps the weak pull-ups off on pins a1–a8. Every other pin that can be a
digital input gets one:

| Place | a1–a8 (RE12–15 / RG6–9) | Every other digital-input pin |
|---|---|---|
| `pin_declare_internal()`, digital-input branch | `CNPUECLR`/`CNPUGCLR` only; `//CNPUESET` (pin.c:94) and `//CNPUGSET` (pin.c:118) commented out with `XXX -- WHY DOES THIS BREAK TOASTER ANALOG INPUT???` | `CNPUxSET`: a0/RB7 pin.c:77, b0–b2/RB4–6 pin.c:145, b3–b8/RB10–15 pin.c:165, e1/RC6 pin.c:180, e2–e3/RA4,RA10 pin.c:196, s1/RC7 pin.c:211 |
| `pin_initialize()` at boot | `//CNPUE = ~ANSELE;` (pin.c:530), `//CNPUG = ~ANSELG;` (pin.c:534), same XXX note | port A: `CNPUA = ~ANSELA` (src/app/fleascope-hal.c:204); port B is the exception for its own reason, see below |
| Comments | pin.c:64–65 and pin.c:524–525: "we do not enable pullups on any pins scanned by ADC because doing so causes other scanned ADCs to get the wrong values … I don't understand why!" | — |

## Why it was built

The history shows the pull-ups were removed to protect analog reads of a1–a8 themselves
through the shared ADC:

- 36b2ccf (2023-09-21, initial import): the boot-time `CNPUE`/`CNPUG` lines are already commented
  out with the XXX note. The same XXX note sat on the shared ADC sample time,
  `ADCCON2bits.SAMC = 200; // XXX -- WHY DOES 2 BREAK TOASTER ANALOG INPUT???`. The "toaster"
  test (docs/history/bugs.txt:27) read analog values on these pins through the shared ADC.
- e9f7266 / 125b185 (2024-01-02): the boot-time pull-ups were turned on and back off again.
- 7272169 (2024-01-03, v2.27e, checksum 0x2a37): the per-declare `CNPU{E,G}SET` were also commented out
  and the "pins scanned by ADC" comments were added. CHANGELOG.md:353–354 and
  docs/history/bugs.txt:7 record it as "Pull-ups disabled on analog pins a0–a8; … incompatible
  with ADC scanning".

## Re-verified: the payers named in the code are gone

- **The shared ADC7 scan of AN12–AN19 (a1–a8):** removed in 9c1752c (PR #78, CHANGELOG.md:53–58).
  `src/platform/adc.c` now sets only the ADC clock, warm-up and shared-ADC timing. A grep of
  `src/` for `ADCCSS|ADC7|ADCDATA|GSWTRG|adc_timer_poll` finds nothing. The only ADC triggers left
  are the dedicated ADC0–4 in `src/app/fleascope-hal.c:182–186`, sampling AN0/RA0, AN1/RA1,
  AN2/RB0, AN3/RB1 and AN9/RA11 (fleascope-hal.c:200–207). None of those is a1–a8.
- **"Toaster analog input" (analog pin mode on a1–a8):** removed in 9e5f3ec and 87a04d2
  (CHANGELOG.md:44–49). `pin_declare_internal()` asserts digital input or output
  (pin.c:59), and `adc_get_value()` no longer exists. Nothing can read a1–a8 as analog any more.

## Payers the proposal did not count

1. **The author's own rule for analog front ends.** docs/history/bugs.txt:84 says "pullups for
   all unused/disconnected pins -- not near analog sample pins!!!". That reason does not depend
   on the scan. It is about pull-ups physically near the pins the scope samples. Whether RE12–15
   or RG6–9 count as "near" AN0–3/AN9 or the op-amp inputs (RC0/RC2, fleascope-hal.c:223) is
   a board-layout question. Only measurement can answer it.
2. **Port B shows the project already deciding against default pull-ups on user-facing inputs.**
   fleascope-hal.c:208 keeps `//CNPUB = ~ANSELB; // do not enable pullups for logic analyzer
   inputs!`, the fix for Bug #3 (CHANGELOG.md:319–320, "Weak pull-up resistors (7 kΩ–22 kΩ) …
   interfering with I²C bus signals"). a1–a8 are not logic-analyzer inputs (digital_stream and
   the scope trigger read only `PORTB`, src/app/digital-stream-command.c:86 and
   scope-command.c:222–242). The same concern still applies to any user circuit wired to a1–a8.

## How a1–a8 are actually reached today

- **Boot:** `pin_initialize()` sets `TRISE = TRISG = 0xffff` and `ANSELE = ANSELG = 0` (pin.c:528–533).
  a1–a8 are therefore floating digital inputs from reset until the first capture. This is
  the only state the boot-time `CNPUE`/`CNPUG` lines would change.
- **`scope` / `stream`:** declare a0–a8 as digital **outputs** (scope-command.c:37–45,
  stream-command.c:44–52). The output branch clears the pull-up, and nothing turns the pins back
  into inputs before reset.
- **Digital-input branch of `pin_declare_internal()` for a1–a8:** reached only through
  `pin_assign(pin_assignment_safemode, pin)` (pin.c:479–480) when the persisted flash word
  `PARAM_ASSIGNMENTS_BEGIN+1` names one of a1–a8 (pin.c:539–544). No firmware command writes that
  word (`params_set` has no caller in `src/`), so only a parameter left in flash by older
  firmware can reach it. `pin_clear()`'s loop (pin.c:456–460) runs only at boot, when `declared[]` is
  empty.
- [INFERENCE, from the PIC32MK0512GPK064 64-pin pinout, not checked against the datasheet here]
  On this part, port E has only RE12–15 and port G only RG6–9. `CNPUE = ~ANSELE` and
  `CNPUG = ~ANSELG` would therefore touch only a1–a8.

## The simpler design

a1–a8 behave like every other digital-input pin, and the a1–a8 exception goes away:

- pin.c:94, pin.c:118: `CNPUESET = 1 << offset;` / `CNPUGSET = 1 << offset;` (uncommented, XXX
  note dropped).
- pin.c:530, pin.c:534: `CNPUE = ~ANSELE; // keep inputs at low power`, and the same for G.
- pin.c:64–65, pin.c:524–525: delete the "pins scanned by ADC" comments.
- CHANGELOG `[Unreleased]` → `### Changed`: "a1–a8 now have their weak pull-ups enabled while
  they are digital inputs (from reset until the first `scope`/`stream`); they used to float."

## What would be removed, and the cost (production code only)

- Production statements: **+4** (four commented-out register writes become code), **−0**.
  Production code does **not** shrink. The gain is one fewer concept: a1–a8 stop being the one
  pin group with a different pull-up rule.
- Comments: −4 lines of stale "pins scanned by ADC" text and four XXX notes.
- The alternative outcome (keep pull-ups off) changes 0 production lines. It rewrites the
  comments at pin.c:64–65, 94, 118, 524–525, 530 and 534 with the measured cause, or with
  bugs.txt:84's rule if that turns out to be the reason.

## What breaks, and for whom

- **Users with circuits on a1–a8 between power-up and the first capture.** A floating input
  becomes a pull-up of roughly 7–22 kΩ to 3.3 V. This is harmless for push-pull drivers. It can
  bias high-impedance sources, open-drain or I²C lines, or analog signals the user probes
  through those header pins. This is the Bug #3 failure mode, moved to another port.
- **Scope/stream analog accuracy:** unknown. The documented mechanism (shared-ADC scan) is gone.
  The undocumented one ("I don't understand why", plus bugs.txt:84) was never identified.
- **Boot strap on a0/RB7** (fleascope-hal.c:210–220): not touched. Still worth a regression check,
  because it is the other boot-time pull-up.
- **Persisted state:** none. No flash or wire format carries pull-up state.

## Hardware check that decides it

On a Flea-Scope running the current build:

1. Baseline: `scope` and `stream` captures on all inputs against 4a8ec67. Check the a0/RB7
   WinUSB boot strap.
2. Apply the four uncommented lines. Repeat step 1 with a1–a8 (a) floating and (b) driven to
   0 V / 3.3 V / a toggling signal. Compare offset and noise on every analog channel.
3. Measure a1–a8 at the header after boot: about 3.3 V expected with the change, floating
   without it.

## The question for the human

**Should a1–a8 get weak pull-ups while they are digital inputs, like every other digital-input pin, now that the
shared-ADC scan and the analog pin mode are both gone?**

- If yes, and the bench check in step 2 shows no analog change: apply "The simpler design" and
  add the CHANGELOG entry above. That knowingly adds a pull-up to user-facing header pins, which
  Bug #3 argued against for port B.
- If no, or if the bench check shows an effect: keep them off. Replace the XXX and "scanned by
  ADC" comments with the real reason, either the measured effect or "no default pull-ups on
  user-facing inputs" (Bug #3, bugs.txt:84). Then delete the four commented-out writes.
