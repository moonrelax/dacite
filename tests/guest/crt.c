/* Point d'entrée des invités de test : entry(args, exit_fn). */
#include "ps5.h"
struct proc_param { u64 size; u32 magic, entries, sdk_version, pad; };
__attribute__((section(".data.sce_process_param"), used))
const struct proc_param sceProcParam = { sizeof(struct proc_param), 0x4942524F, 1, 0x05000000, 0 };

int main(int argc, char **argv);
struct args { i64 argc; char *argv[32]; };

void _start(struct args *a, void (*exit_fn)(void))
{
    (void)exit_fn;
    exit(main((int)a->argc, a->argv));
}
