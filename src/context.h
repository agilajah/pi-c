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

/* Decode base64 image data into a 0600 temp file under /tmp/pi_tool_img_<pid>_<seq>.<ext>
 * (rejecting > 8 MB decoded) and write the path to path_out. Returns true on success. */
bool pi_tool_save_image_b64(const char *mime_type, const char *b64_data, char *path_out, size_t path_cap);

/* Scan tool result text for [pi-image:<mime>:<path>] markers (up to max_images, max 4 MB each)
 * and attach them as base64 PI_BLOCK_IMAGE blocks on msg. Returns count attached. */
size_t pi_tool_attach_result_images(const char *cwd, const char *tool_text, PiMessage *msg, size_t max_images);

/* Canonicalize a filesystem path via realpath(PATH_MAX) with clean fallback. */
bool pi_context_canonical_path(const char *path, char *out, size_t cap);

/* Pure-C .git inspection helpers (zero subprocess / popen overhead). */
bool pi_git_find_root(const char *dir, char *top_out, size_t top_cap, char *git_dir_out, size_t git_dir_cap);
bool pi_git_read_head(const char *dir, char *branch_out, size_t branch_cap, char *short_sha_out, size_t sha_cap);

/* List discovered skill names/paths for /help or diagnostics */
void pi_context_list_skills(const char *cwd, StrBuf *out);

#endif /* PI_CONTEXT_H */
