#ifndef PI_CONTEXT_H
#define PI_CONTEXT_H

#include "str.h"
#include "tools.h"
#include <stdbool.h>
#include <stddef.h>

/* Build the full Pi system prompt including discovered AGENTS.md/CLAUDE.md,
 * .pi/SYSTEM.md, skills summary, and extension system notes. */
char *pi_context_build_system_prompt(const char *cwd, const PiExtRuntime *rt);

/* Expand @path file references inside a user prompt. */
char *pi_context_expand_at_files(const char *cwd, const char *prompt, const char *const *extra_files, size_t extra_count);

/* List discovered skill names/paths for /help or diagnostics */
void pi_context_list_skills(const char *cwd, StrBuf *out);

#endif /* PI_CONTEXT_H */
