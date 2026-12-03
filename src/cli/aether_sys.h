/* aether CLI: v0.3 userland commands (user, group, session, network, storage, ipc, service register..., system audit).
 * See docs/cli.md. Each returns -1 when the command is not one of theirs, else the aether exit code. */
#ifndef AETHER_CLI_SYS_H
#define AETHER_CLI_SYS_H

#include <stdio.h>

int  aether_sys_command(const char *root, const char *cmd, int argc, char **argv);
int  aether_sys_service(const char *root, int argc, char **argv);   /* available|register|unregister|check|sync */
int  aether_sys_audit(const char *root, FILE *o);                   /* `system audit`: 0 clean, 1 findings */
void aether_sys_status(const char *root, FILE *o);                  /* extra lines for `system status` */
void aether_sys_usage(FILE *o);

#endif
