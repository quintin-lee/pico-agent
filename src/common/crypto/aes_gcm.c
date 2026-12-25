#include "common/crypto/aes_gcm.h"

#include <limits.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <string.h>

#define MF_GCM_IV_LEN  12
#define MF_GCM_TAG_LEN 16

int
mf_aes_gcm_encrypt(const uint8_t  key[32],
                   const uint8_t  iv[12],
                   const uint8_t* aad,
                   size_t         aad_len,
                   const uint8_t* pt,
                   size_t         pt_len,
                   uint8_t*       out_ct_and_tag,
                   size_t*        out_len)
{
    if (!key || !iv || !out_ct_and_tag || !out_len || pt_len > (size_t)INT_MAX ||
        aad_len > (size_t)INT_MAX) {
        return -1;
    }

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) {
        return -1;
    }

    int len = 0;
    int ct_len = 0;
    int final_len = 0;

    if (EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, NULL, NULL) != 1 ||
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, MF_GCM_IV_LEN, NULL) != 1 ||
        EVP_EncryptInit_ex(ctx, NULL, NULL, key, iv) != 1) {
        EVP_CIPHER_CTX_free(ctx);
        return -1;
    }

    if (aad && aad_len > 0) {
        if (EVP_EncryptUpdate(ctx, NULL, &len, aad, (int)aad_len) != 1) {
            EVP_CIPHER_CTX_free(ctx);
            return -1;
        }
    }

    if (pt && pt_len > 0) {
        if (EVP_EncryptUpdate(ctx, out_ct_and_tag, &len, pt, (int)pt_len) != 1) {
            EVP_CIPHER_CTX_free(ctx);
            return -1;
        }
        ct_len = len;
    }

    if (EVP_EncryptFinal_ex(ctx, out_ct_and_tag + ct_len, &final_len) != 1) {
        EVP_CIPHER_CTX_free(ctx);
        return -1;
    }
    ct_len += final_len;

    if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, MF_GCM_TAG_LEN, out_ct_and_tag + ct_len) !=
        1) {
        EVP_CIPHER_CTX_free(ctx);
        return -1;
    }

    EVP_CIPHER_CTX_free(ctx);
    *out_len = (size_t)ct_len + MF_GCM_TAG_LEN;
    return 0;
}

int
mf_aes_gcm_decrypt(const uint8_t  key[32],
                   const uint8_t  iv[12],
                   const uint8_t* aad,
                   size_t         aad_len,
                   const uint8_t* ct_and_tag,
                   size_t         ct_and_tag_len,
                   uint8_t*       out_pt,
                   size_t*        out_len)
{
    if (!key || !iv || !ct_and_tag || !out_len || ct_and_tag_len < MF_GCM_TAG_LEN ||
        aad_len > (size_t)INT_MAX) {
        return -1;
    }

    size_t ct_len = ct_and_tag_len - MF_GCM_TAG_LEN;
    if (ct_len > (size_t)INT_MAX || (ct_len > 0 && !out_pt)) {
        return -1;
    }

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) {
        return -1;
    }

    int len = 0;
    int pt_len = 0;
    int final_len = 0;

    if (EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, NULL, NULL) != 1 ||
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, MF_GCM_IV_LEN, NULL) != 1 ||
        EVP_DecryptInit_ex(ctx, NULL, NULL, key, iv) != 1) {
        EVP_CIPHER_CTX_free(ctx);
        return -1;
    }

    if (aad && aad_len > 0) {
        if (EVP_DecryptUpdate(ctx, NULL, &len, aad, (int)aad_len) != 1) {
            EVP_CIPHER_CTX_free(ctx);
            return -1;
        }
    }

    if (ct_len > 0) {
        if (EVP_DecryptUpdate(ctx, out_pt, &len, ct_and_tag, (int)ct_len) != 1) {
            EVP_CIPHER_CTX_free(ctx);
            return -1;
        }
        pt_len = len;
    }

    uint8_t tag[MF_GCM_TAG_LEN];
    memcpy(tag, ct_and_tag + ct_len, MF_GCM_TAG_LEN);
    if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, MF_GCM_TAG_LEN, tag) != 1) {
        EVP_CIPHER_CTX_free(ctx);
        return -1;
    }

    int ok = EVP_DecryptFinal_ex(ctx, out_pt ? (out_pt + pt_len) : NULL, &final_len);
    EVP_CIPHER_CTX_free(ctx);
    OPENSSL_cleanse(tag, sizeof(tag));

    if (ok <= 0) {
        if (out_pt && ct_len > 0) {
            OPENSSL_cleanse(out_pt, ct_len);
        }
        return -1;
    }
    *out_len = (size_t)(pt_len + final_len);
    return 0;
}
