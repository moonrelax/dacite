/* NID : identifiant de 11 caractères d'un symbole importé/exporté.
 * NID = base64 (alphabet A-Z a-z 0-9 + -) des 8 premiers octets de
 * SHA-1(nom || suffixe fixe), lus comme un entier 64 bits little-endian
 * puis écrits en big-endian (64 bits -> 11 caractères, 4 bits de bourrage). */
#ifndef PS5EMU_NID_H
#define PS5EMU_NID_H
#include <stdint.h>
#include <stdbool.h>

uint64_t nid_hash(const char *name);                 /* valeur 64 bits */
void     nid_encode(uint64_t v, char out[12]);       /* -> 11 car. + NUL */
bool     nid_decode(const char *s, uint64_t *v);     /* lit 11 car. */
void     nid_of(const char *name, char out[12]);
/* Décode un petit entier encodé (ids de bibliothèque/module "#A#B"). */
bool     nid_decode_small(const char *s, int len, uint32_t *v);

#endif
