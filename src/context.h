#ifndef PI_CONTEXT_H
#define PI_CONTEXT_H

#include "provider.h"
#include "str.h"
#include "tools.h"
#include <stdbool.h>
#include <stddef.h>

/* Build the full Pi system prompt including discovered AGENTS.md/CLAUDE.md,
 * .pi/SYSTEM.md, skills summary, and extension system notes. */
char *pi_context_build_system_prompt(const char *cwd, const PiExtRuntime *rt);

/* Return MIME type ("image/png", etc.) if path has an image extension, else NULL. */
const char *pi_image_mime_for_path(const char *path);

/* Expand @path file references inside a user prompt (skips binary image bytes). */
char *pi_context_expand_at_files(const char *cwd, const char *prompt, const char *const *extra_files, size_t extra_count);

/* Attach any @image.{png,jpg,jpeg,webp,gif} files as base64 PI_BLOCK_IMAGE blocks. */
size_t pi_context_attach_images(
    const char *cwd,
    const char *prompt,
    const char *const *extra_files,
    size_t extra_count,
    PiMessage *msg
);

/* List discovered skill names/paths for /help or diagnostics */
void pi_context_list_skills(const char *cwd, StrBuf *out);

#endif /* PI_CONTEXT_H */
