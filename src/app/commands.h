// *** commands.h *****************************************************
// SPDX-License-Identifier: Parity-7.0.0

extern char *volatile main_command;
extern bool main_prompt;

// cleared by Ctrl-C (stop()) to end a running capture or stream
extern volatile bool run_stop;

extern const char * const help_about;

void
__attribute__((noreturn))
main_run(void);

void
main_initialize(void);
