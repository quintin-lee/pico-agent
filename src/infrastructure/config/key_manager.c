/**
 * @file key_manager.c
 * @brief RSA key pair lifecycle management, dual-slot smooth rotation and asymmetric encrypt/decrypt implementation
 */

#include "infrastructure/config/key_manager.h"
#include "infrastructure/config/key_manager_priv.h"
#include "infrastructure/config/secret.h"
#include "csilk/crypto/cipher.h"
#include "csilk/drivers/cipher.h"
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

typedef struct {
    bool   valid;
    char   pub_pem[KEY_MANAGER_PRIV_PEM_BUF_CAP];
    char   priv_pem[KEY_MANAGER_PRIV_PEM_BUF_CAP];
    char   kid[AUTH_KEY_KID_HEX_LEN + 1];
    time_t created_at;
    time_t expires_at;
} rsa_key_slot_t;

static rsa_key_slot_t   g_active_slot;
static rsa_key_slot_t   g_previous_slot;
static pthread_rwlock_t g_key_rwlock = PTHREAD_RWLOCK_INITIALIZER;

static int
compute_spki_kid(const char* pub_pem, char out_kid[AUTH_KEY_KID_HEX_LEN + 1])
{
    if (!pub_pem || !pub_pem[0] || !out_kid) {
        return -1;
    }
    BIO* bio = BIO_new_mem_buf(pub_pem, -1);
    if (!bio) {
        return -1;
    }
    EVP_PKEY* pkey = PEM_read_bio_PUBKEY(bio, NULL, NULL, NULL);
    BIO_free(bio);
    if (!pkey) {
        return -1;
    }

    unsigned char* der = NULL;
    int            der_len = i2d_PUBKEY(pkey, &der);
    EVP_PKEY_free(pkey);
    if (der_len <= 0 || !der) {
        return -1;
    }

    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int  digest_len = 0;
    int           ok = EVP_Digest(der, (size_t)der_len, digest, &digest_len, EVP_sha256(), NULL);
    OPENSSL_free(der);
    if (ok != 1 || digest_len < 8) {
        return -1;
    }

    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 8; i++) {
        out_kid[i * 2] = hex[(digest[i] >> 4) & 0x0F];
        out_kid[i * 2 + 1] = hex[digest[i] & 0x0F];
    }
    out_kid[AUTH_KEY_KID_HEX_LEN] = '\0';
    return 0;
}

static int
load_pem_pair_from_file(const char* path,
                        char        pub_pem[KEY_MANAGER_PRIV_PEM_BUF_CAP],
                        char        priv_pem[KEY_MANAGER_PRIV_PEM_BUF_CAP])
{
    if (!path || !path[0]) {
        return -1;
    }
    BIO* fbio = BIO_new_file(path, "r");
    if (!fbio) {
        return -1;
    }
    EVP_PKEY* pkey = PEM_read_bio_PrivateKey(fbio, NULL, NULL, NULL);
    BIO_free(fbio);
    if (!pkey) {
        return -1;
    }
    if (!EVP_PKEY_is_a(pkey, "RSA") || EVP_PKEY_bits(pkey) < 2048) {
        EVP_PKEY_free(pkey);
        return -1;
    }

    BIO* priv_bio = BIO_new(BIO_s_mem());
    BIO* pub_bio = BIO_new(BIO_s_mem());
    if (!priv_bio || !pub_bio) {
        BIO_free(priv_bio);
        BIO_free(pub_bio);
        EVP_PKEY_free(pkey);
        return -1;
    }

    if (PEM_write_bio_PrivateKey(priv_bio, pkey, NULL, NULL, 0, NULL, NULL) != 1 ||
        PEM_write_bio_PUBKEY(pub_bio, pkey) != 1) {
        BIO_free(priv_bio);
        BIO_free(pub_bio);
        EVP_PKEY_free(pkey);
        return -1;
    }
    EVP_PKEY_free(pkey);

    BUF_MEM* priv_mem = NULL;
    BUF_MEM* pub_mem = NULL;
    BIO_get_mem_ptr(priv_bio, &priv_mem);
    BIO_get_mem_ptr(pub_bio, &pub_mem);
    if (!priv_mem || !pub_mem || priv_mem->length == 0 || pub_mem->length == 0 ||
        priv_mem->length >= KEY_MANAGER_PRIV_PEM_BUF_CAP || pub_mem->length >= KEY_MANAGER_PRIV_PEM_BUF_CAP) {
        BIO_free(priv_bio);
        BIO_free(pub_bio);
        return -1;
    }

    memcpy(priv_pem, priv_mem->data, priv_mem->length);
    priv_pem[priv_mem->length] = '\0';
    memcpy(pub_pem, pub_mem->data, pub_mem->length);
    pub_pem[pub_mem->length] = '\0';

    BIO_free(priv_bio);
    BIO_free(pub_bio);
    return 0;
}

static int
generate_slot(rsa_key_slot_t* out_slot, const char* key_path)
{
    if (!out_slot) {
        return -1;
    }
    memset(out_slot, 0, sizeof(*out_slot));

    bool loaded = false;
    if (key_path && key_path[0]) {
        if (load_pem_pair_from_file(key_path, out_slot->pub_pem, out_slot->priv_pem) == 0) {
            loaded = true;
        } else {
            fprintf(stderr, "auth_key_init: failed to load RSA_KEY_PATH '%s'\n", key_path);
            return -1;
        }
    }

    if (!loaded) {
        size_t pub_cap = sizeof(out_slot->pub_pem);
        size_t priv_cap = sizeof(out_slot->priv_pem);
        if (csilk_rsa_generate_keypair(out_slot->pub_pem,
                                       &pub_cap,
                                       out_slot->priv_pem,
                                       &priv_cap) != 0) {
            return -1;
        }
    }

    if (compute_spki_kid(out_slot->pub_pem, out_slot->kid) != 0) {
        OPENSSL_cleanse(out_slot, sizeof(*out_slot));
        return -1;
    }
    out_slot->created_at = time(NULL);
    out_slot->expires_at = 0;
    out_slot->valid = true;
    return 0;
}

int
auth_key_init(void)
{
    char        path_buf[512] = {0};
    const char* key_path = config_env_get("RSA_KEY_PATH", path_buf, sizeof(path_buf), NULL);

    rsa_key_slot_t fresh;
    if (generate_slot(&fresh, (key_path && key_path[0]) ? key_path : NULL) != 0) {
        fprintf(stderr, "auth_key_init: RSA keygen failed\n");
        return -1;
    }

    pthread_rwlock_wrlock(&g_key_rwlock);
    OPENSSL_cleanse(&g_previous_slot, sizeof(g_previous_slot));
    OPENSSL_cleanse(&g_active_slot, sizeof(g_active_slot));
    g_active_slot = fresh;
    pthread_rwlock_unlock(&g_key_rwlock);
    OPENSSL_cleanse(&fresh, sizeof(fresh));
    return 0;
}

int
auth_key_rotate(int grace_sec)
{
    rsa_key_slot_t fresh;
    if (generate_slot(&fresh, NULL) != 0) {
        return -1;
    }
    int grace = grace_sec > 0 ? grace_sec : 300;

    pthread_rwlock_wrlock(&g_key_rwlock);
    OPENSSL_cleanse(&g_previous_slot, sizeof(g_previous_slot));
    if (g_active_slot.valid) {
        g_previous_slot = g_active_slot;
        g_previous_slot.expires_at = time(NULL) + grace;
        g_previous_slot.valid = true;
    }
    OPENSSL_cleanse(&g_active_slot, sizeof(g_active_slot));
    g_active_slot = fresh;
    pthread_rwlock_unlock(&g_key_rwlock);
    OPENSSL_cleanse(&fresh, sizeof(fresh));
    return 0;
}

mf_enc_mode_t
auth_key_get_enc_mode(void)
{
    char        buf[32] = {0};
    const char* val = config_env_get("API_ENCRYPTION", buf, sizeof(buf), "optional");
    if (!val || !val[0]) {
        return MF_ENC_MODE_OPTIONAL;
    }
    if (strcasecmp(val, "off") == 0 || strcmp(val, "0") == 0 || strcasecmp(val, "false") == 0) {
        return MF_ENC_MODE_OFF;
    }
    if (strcasecmp(val, "required") == 0 || strcasecmp(val, "strict") == 0 ||
        strcasecmp(val, "force") == 0) {
        return MF_ENC_MODE_REQUIRED;
    }
    return MF_ENC_MODE_OPTIONAL;
}

const char*
auth_key_get_enc_mode_str(void)
{
    switch (auth_key_get_enc_mode()) {
        case MF_ENC_MODE_OFF:
            return "off";
        case MF_ENC_MODE_REQUIRED:
            return "required";
        case MF_ENC_MODE_OPTIONAL:
        default:
            return "optional";
    }
}

int
auth_key_get_kid(char out_kid[17])
{
    if (!out_kid) {
        return -1;
    }
    pthread_rwlock_rdlock(&g_key_rwlock);
    if (!g_active_slot.valid) {
        pthread_rwlock_unlock(&g_key_rwlock);
        out_kid[0] = '\0';
        return -1;
    }
    memcpy(out_kid, g_active_slot.kid, AUTH_KEY_KID_HEX_LEN + 1);
    pthread_rwlock_unlock(&g_key_rwlock);
    return 0;
}

bool
auth_key_has_valid_kid(const char* kid)
{
    if (!kid || !kid[0]) {
        return false;
    }
    time_t now = time(NULL);
    bool   matched = false;
    pthread_rwlock_rdlock(&g_key_rwlock);
    if (g_active_slot.valid && strcmp(kid, g_active_slot.kid) == 0) {
        matched = true;
    } else if (g_previous_slot.valid && now <= g_previous_slot.expires_at &&
               strcmp(kid, g_previous_slot.kid) == 0) {
        matched = true;
    }
    pthread_rwlock_unlock(&g_key_rwlock);
    return matched;
}

const char*
auth_key_get_public_pem(void)
{
    return g_active_slot.pub_pem;
}

const char*
auth_key_get_private_pem(void)
{
    return g_active_slot.priv_pem;
}

int
auth_key_copy_private_pem(char* out_buf, size_t out_cap)
{
    if (!out_buf || out_cap == 0) {
        return -1;
    }
    int rc = -1;
    pthread_rwlock_rdlock(&g_key_rwlock);
    if (g_active_slot.valid) {
        size_t len = strlen(g_active_slot.priv_pem);
        if (len + 1 <= out_cap) {
            memcpy(out_buf, g_active_slot.priv_pem, len + 1);
            rc = 0;
        }
    }
    pthread_rwlock_unlock(&g_key_rwlock);
    return rc;
}

bool
key_manager_priv_copy_active_pub(char out_pub[KEY_MANAGER_PRIV_PEM_BUF_CAP],
                                 char out_kid[AUTH_KEY_KID_HEX_LEN + 1])
{
    bool valid = false;
    pthread_rwlock_rdlock(&g_key_rwlock);
    if (g_active_slot.valid) {
        snprintf(out_pub, KEY_MANAGER_PRIV_PEM_BUF_CAP, "%s", g_active_slot.pub_pem);
        memcpy(out_kid, g_active_slot.kid, AUTH_KEY_KID_HEX_LEN + 1);
        valid = true;
    }
    pthread_rwlock_unlock(&g_key_rwlock);
    return valid;
}

int
key_manager_priv_copy_priv_for_kid(const char* kid,
                                   char        out_priv[KEY_MANAGER_PRIV_PEM_BUF_CAP],
                                   size_t*     out_priv_len)
{
    time_t now = time(NULL);
    int    rc = AUTH_KEY_ERR_EXPIRED_KID;

    pthread_rwlock_rdlock(&g_key_rwlock);
    if (g_active_slot.valid && (!kid || strcmp(kid, g_active_slot.kid) == 0)) {
        size_t len = strlen(g_active_slot.priv_pem);
        memcpy(out_priv, g_active_slot.priv_pem, len + 1);
        *out_priv_len = len;
        rc = 0;
    } else if (kid && g_previous_slot.valid && now <= g_previous_slot.expires_at &&
               strcmp(kid, g_previous_slot.kid) == 0) {
        size_t len = strlen(g_previous_slot.priv_pem);
        memcpy(out_priv, g_previous_slot.priv_pem, len + 1);
        *out_priv_len = len;
        rc = 0;
    }
    pthread_rwlock_unlock(&g_key_rwlock);
    return rc;
}

void
key_manager_priv_copy_priv_pair(char    active_priv[KEY_MANAGER_PRIV_PEM_BUF_CAP],
                                size_t* active_len,
                                bool*   has_active,
                                char    prev_priv[KEY_MANAGER_PRIV_PEM_BUF_CAP],
                                size_t* prev_len,
                                bool*   has_prev)
{
    time_t now = time(NULL);
    *has_active = false;
    *has_prev = false;

    pthread_rwlock_rdlock(&g_key_rwlock);
    if (g_active_slot.valid) {
        *active_len = strlen(g_active_slot.priv_pem);
        memcpy(active_priv, g_active_slot.priv_pem, *active_len + 1);
        *has_active = true;
    }
    if (g_previous_slot.valid && now <= g_previous_slot.expires_at) {
        *prev_len = strlen(g_previous_slot.priv_pem);
        memcpy(prev_priv, g_previous_slot.priv_pem, *prev_len + 1);
        *has_prev = true;
    }
    pthread_rwlock_unlock(&g_key_rwlock);
}
