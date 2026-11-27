/* libSceAppContent HLE : paramètres d'application lus dans le vrai
 * sce_sys/param.json du jeu (userDefinedParam1..4), lus une seule fois. */
#include "hle.h"
#include "log.h"
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define APPC_ERR_PARAMETER ((int)0x80D90002)
#define SKU_FLAG_FULL      3   /* id 0 : version complète (pas de démo/essai) */

static int  g_udp[4];
static int  g_udp_ok[4];
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static void load_params(void)
{
    char path[4200];
    snprintf(path, sizeof path, "%s/sce_sys/param.json", g_emu.app0);
    FILE *f = fopen(path, "rb");
    if (!f) { LOG_INFO("AppContent : %s introuvable", path); return; }
    static char buf[1 << 16];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    for (int i = 0; i < 4; i++) {
        char key[32];
        snprintf(key, sizeof key, "\"userDefinedParam%d\"", i + 1);
        const char *p = strstr(buf, key);
        if (!p) continue;
        p = strchr(p + strlen(key), ':');
        if (!p) continue;
        char *end;
        long v = strtol(p + 1, &end, 0);
        if (end == p + 1) continue;
        g_udp[i] = (int)v;
        g_udp_ok[i] = 1;
    }
}

/* Initialize(initParam, bootParam) : attr du bootParam (offset 4) = 0. */
static int sceAppContentInitialize(const void *init, void *boot)
{
    if (!init || !boot) return APPC_ERR_PARAMETER;
    memset((char *)boot + 4, 0, 4);
    pthread_once(&g_once, load_params);
    return 0;
}

static int sceAppContentAppParamGetInt(uint32_t id, int32_t *value)
{
    if (!value) return APPC_ERR_PARAMETER;
    if (id == 0) { *value = SKU_FLAG_FULL; return 0; }
    if (id > 4) return APPC_ERR_PARAMETER;
    pthread_once(&g_once, load_params);
    if (!g_udp_ok[id - 1]) return APPC_ERR_PARAMETER;
    *value = g_udp[id - 1];
    return 0;
}

const hle_sym hle_appcontent_syms[] = {
    HLE(sceAppContentInitialize),
    HLE(sceAppContentAppParamGetInt),
};
const size_t hle_appcontent_count = sizeof hle_appcontent_syms / sizeof *hle_appcontent_syms;
