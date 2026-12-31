#ifndef PI_PACKAGES_H
#define PI_PACKAGES_H

#include <stdbool.h>
#include <stddef.h>

int pi_packages_cli(int argc, char **argv, const char *cwd);
int pi_packages_config_cli(int argc, char **argv, const char *cwd);
char **pi_packages_dirs(const char *cwd, size_t *out_count);
void pi_packages_free_dirs(char **dirs, size_t count);

#endif /* PI_PACKAGES_H */
