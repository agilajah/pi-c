#ifndef PI_REBUILD_H
#define PI_REBUILD_H

#include "tools.h"
#include <stdbool.h>
#include <stddef.h>

#ifndef PI_SRC_DIR
#define PI_SRC_DIR "."
#endif

typedef struct PiRebuildOptions {
    const char *cwd;
    const char *target_bin;     /* path to output binary (e.g. argv[0] or <src>/pi) */
    bool no_default_ext;
    const char *extra_files[16];
    size_t extra_count;
} PiRebuildOptions;

/* Discover extension .c files, regenerate src/ext_registry.inc, compile with FTLC
 * (falling back to cc), and atomically replace target_bin. */
bool pi_rebuild_self(const PiRebuildOptions *opts, StrBuf *log_out);

/* CLI helpers for `pi ext ...` */
int pi_ext_cmd_list(const PiExtRuntime *rt);
int pi_ext_cmd_new(const char *cwd, const char *name, bool global);
int pi_ext_cmd_add(const char *cwd, const char *file_path, bool global);

/* Locate compiler: $PI_CC -> ftlc on PATH or ~/.ftlc/bin/ftlc -> cc */
char *pi_find_compiler(void);

#endif /* PI_REBUILD_H */
