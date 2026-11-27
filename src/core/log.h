/* Journalisation. LOG_LEVEL fixé à la compilation :
 * 0 = rien, 1 = erreurs, 2 = + infos (défaut), 3 = + traces (chemins chauds).
 * Les niveaux désactivés ne génèrent aucun code. */
#ifndef PS5EMU_LOG_H
#define PS5EMU_LOG_H
#include <stdio.h>

#ifndef LOG_LEVEL
#define LOG_LEVEL 2
#endif

#if LOG_LEVEL >= 1
#define LOG_ERR(...)  (fprintf(stderr, "[ps5emu] ERREUR: " __VA_ARGS__), fputc('\n', stderr))
#else
#define LOG_ERR(...)  ((void)0)
#endif
#if LOG_LEVEL >= 2
#define LOG_INFO(...) (fprintf(stderr, "[ps5emu] " __VA_ARGS__), fputc('\n', stderr))
#else
#define LOG_INFO(...) ((void)0)
#endif
#if LOG_LEVEL >= 3
#define LOG_TRACE(...) (fprintf(stderr, "[ps5emu] trace: " __VA_ARGS__), fputc('\n', stderr))
#else
#define LOG_TRACE(...) ((void)0)
#endif

#endif
