#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "psa/crypto.h"

typedef struct mbedtls_sha256_context mbedtls_sha256_context;

enum { SHA_SLOTS = 8 };

typedef struct {
    const void *owner;
    psa_hash_operation_t op;
    bool active;
} sha_slot_t;

static sha_slot_t s_slots[SHA_SLOTS];

static sha_slot_t *find_slot(const void *owner, bool create) {
    for (int i = 0; i < SHA_SLOTS; i++) {
        if (s_slots[i].active && s_slots[i].owner == owner) return &s_slots[i];
    }
    if (!create) return NULL;
    for (int i = 0; i < SHA_SLOTS; i++) {
        if (!s_slots[i].active) {
            s_slots[i].owner = owner;
            s_slots[i].op = psa_hash_operation_init();
            s_slots[i].active = true;
            return &s_slots[i];
        }
    }
    return NULL;
}

void mbedtls_sha256_init(mbedtls_sha256_context *ctx) {
    (void)ctx;
}

void mbedtls_sha256_free(mbedtls_sha256_context *ctx) {
    sha_slot_t *s = find_slot(ctx, false);
    if (s) {
        psa_hash_abort(&s->op);
        s->active = false;
        s->owner = NULL;
    }
}

int mbedtls_sha256_starts(mbedtls_sha256_context *ctx, int is224) {
    (void)is224;
    psa_crypto_init();
    mbedtls_sha256_free(ctx);
    sha_slot_t *s = find_slot(ctx, true);
    if (!s) return -1;
    return psa_hash_setup(&s->op, PSA_ALG_SHA_256) == PSA_SUCCESS ? 0 : -1;
}

int mbedtls_sha256_update(mbedtls_sha256_context *ctx, const unsigned char *input, size_t ilen) {
    if (!input || ilen == 0) return 0;
    sha_slot_t *s = find_slot(ctx, false);
    if (!s) return -1;
    return psa_hash_update(&s->op, input, ilen) == PSA_SUCCESS ? 0 : -1;
}

int mbedtls_sha256_finish(mbedtls_sha256_context *ctx, unsigned char *output) {
    sha_slot_t *s = find_slot(ctx, false);
    if (!s) return -1;
    size_t out_len = 0;
    psa_status_t st = psa_hash_finish(&s->op, output, 32, &out_len);
    s->active = false;
    s->owner = NULL;
    return st == PSA_SUCCESS ? 0 : -1;
}
