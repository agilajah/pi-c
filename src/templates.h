#ifndef PI_TEMPLATES_H
#define PI_TEMPLATES_H

#include "str.h"
#include <stdbool.h>
#include <stddef.h>

typedef struct PiPromptTemplate {
    char *name;
    char *description;
    char *body;
    char *path;
} PiPromptTemplate;

typedef struct PiTemplateSet {
    PiPromptTemplate *items;
    size_t count;
    size_t cap;
} PiTemplateSet;

void pi_templates_init(PiTemplateSet *ts);
void pi_templates_free(PiTemplateSet *ts);
void pi_templates_load(
    PiTemplateSet *ts,
    const char *cwd,
    const char *const *extra_paths,
    size_t extra_count,
    const char *const *pkg_dirs,
    size_t pkg_count,
    bool disabled
);
const PiPromptTemplate *pi_templates_find(const PiTemplateSet *ts, const char *name);
char *pi_templates_expand(const PiPromptTemplate *tpl, const char *args_str);
void pi_templates_list(const PiTemplateSet *ts, StrBuf *out);

#endif /* PI_TEMPLATES_H */
