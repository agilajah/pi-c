#ifndef PI_CONTEXT_H
#define PI_CONTEXT_H

#include "provider.h"
#include "str.h"
#include "tools.h"
#include <stdbool.h>
#include <stddef.h>

typedef struct PiContextOptions {
    const char *system_prompt_override;
    const char *const *append_prompts;
    size_t append_prompt_count;
    const char *const *extra_skills;
    size_t extra_skill_count;
    bool no_skills;
    bool no_context_files;
    const char *agent_mode_note;
    const char *model_label;
} PiContextOptions;

/* Build the full Pi system prompt including discovered AGENTS.md/CLAUDE.md,
 * .pi/SYSTEM.md, skills summary, and extension system notes. */
char *pi_context_build_system_prompt(const char *cwd, const PiExtRuntime *rt);
char *pi_context_build_system_prompt_ex(const char *cwd, const PiExtRuntime *rt, const PiContextOptions *opts);

/* Return MIME type ("image/png", etc.) if path has an image extension, else NULL. */
const char *pi_image_mime_for_path(const char *path);

/* Return media category ("image", "video", "audio", "document", "archive") or NULL. */
const char *pi_media_kind_for_path(const char *path);

/* If raw contains only dropped/quoted/escaped/file:// paths that exist on disk,
 * normalize them to @path / @"path" tokens in out and return true. */
bool pi_normalize_dropped_paths(const char *raw, StrBuf *out, size_t *out_count, char *first_name_out, size_t first_name_cap);

/* Rewrite one or more leading existing filesystem paths (including unbracketed
 * Ghostty drops with backslash-escaped spaces) into @path / @"path" tokens,
 * preserving any trailing prompt text verbatim. */
bool pi_rewrite_leading_dropped_paths(const char *raw, StrBuf *out, size_t *out_count, char *first_name_out, size_t first_name_cap);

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
