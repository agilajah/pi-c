#ifndef PI_MODES_H
#define PI_MODES_H

#include "agent.h"

int pi_run_print(PiAgent *ag, const char *prompt);
int pi_run_json(PiAgent *ag, const char *prompt);
int pi_run_summary(PiAgent *ag, const char *prompt, bool as_json);
int pi_run_ag_ui(PiAgent *ag, const char *prompt);
int pi_run_rpc(PiAgent *ag);
int pi_run_regular_repl(PiAgent *ag, const char *initial_prompt);

#endif /* PI_MODES_H */
