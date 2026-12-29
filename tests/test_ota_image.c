/* Host test: verify an SCFW OTA image with the same TweetNaCl Ed25519
 * verifier the firmware uses (sc_ed25519_verify).
 *
 * Usage: test_ota_image <scfw> <pk_hex>   exits 0 iff signature is valid.
 * Pure C + the two app_ota source files; no ESP-IDF. randombytes is
 * provided by a stub (the verify path never calls it, but the object
 * contains crypto_sign_keypair which references it). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ed25519_internal.h"

extern int sc_ed25519_verify(const unsigned char *sig, const unsigned char *msg,
                             unsigned long long mlen, const unsigned char *pk);

/* Weak stub: never called by the verify path. */
void randombytes(unsigned char *p, unsigned long long n)
{
    (void)p;
    (void)n;
    abort();
}
/* Host stub for the cooperative scheduler point: count calls so the test
 * can prove the chunked SHA-512 path actually splits the hash (and still
 * produces the same digest — the signature must still verify). */
int sc_ota_yield_count;
void sc_ota_yield(void)
{
    sc_ota_yield_count++;
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: %s <scfw> <pk_hex>\n", argv[0]);
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        perror("open");
        return 2;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *data = malloc((size_t)sz);
    if (fread(data, 1, (size_t)sz, f) != (size_t)sz) {
        perror("read");
        return 2;
    }
    fclose(f);

    /* Parse the same header the firmware parses. */
    if (sz < 12 + 64 || memcmp(data, "SCFW", 4) != 0) {
        fprintf(stderr, "bad scfw framing\n");
        return 1;
    }
    unsigned long declared =
        ((unsigned long)data[8] << 24) | ((unsigned long)data[9] << 16) |
        ((unsigned long)data[10] << 8) | (unsigned long)data[11];
    if ((long)(12 + declared + 64) != sz) {
        fprintf(stderr, "declared length mismatch\n");
        return 1;
    }
    const unsigned char *payload = data + 12;
    const unsigned char *sig = payload + declared;

    unsigned char pk[32];
    const char *h = argv[2];
    if (strlen(h) != 64) {
        fprintf(stderr, "pk must be 64 hex chars\n");
        return 2;
    }
    for (int i = 0; i < 32; ++i) {
        unsigned v;
        if (sscanf(h + i * 2, "%2x", &v) != 1) {
            fprintf(stderr, "bad pk hex\n");
            return 2;
        }
        pk[i] = (unsigned char)v;
    }

    int r = sc_ed25519_verify(sig, payload, declared, pk);
    free(data);
    if (r != 0) {
        fprintf(stderr, "sc_ed25519_verify rejected the image\n");
        return 1;
    }
    if (sc_ota_yield_count == 0) {
        fprintf(stderr, "chunked SHA-512 never yielded (payload too small?)\n");
        return 1;
    }
    printf("sc_ed25519_verify: OK (%d scheduler points over %lu bytes)\n",
           sc_ota_yield_count, declared);
    return 0;
}
