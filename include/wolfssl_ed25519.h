/*
  Copyright (c) 2026, MariaDB plc

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation; version 2 of the License.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program; if not, write to the Free Software
  Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1335  USA */

#ifndef WOLFSSL_ED25519_INCLUDED
#define WOLFSSL_ED25519_INCLUDED

/*
  OpenSSL compatibility layer of WolfSSL cannot sign or verify with Ed25519
  keys and lacks EVP_PKEY_get_raw_public_key(), use wolfcrypt directly
*/
#ifdef HAVE_WOLFSSL
#include <openssl/evp.h>
#include <wolfssl/wolfcrypt/ed25519.h>

static inline int wolfssl_ed25519_init(WOLFSSL_EVP_MD_CTX *ctx,
                                       WOLFSSL_EVP_PKEY_CTX **pctx,
                                       WOLFSSL_ENGINE *e,
                                       WOLFSSL_EVP_PKEY *pkey)
{
  if (!(ctx->pctx= wolfSSL_EVP_PKEY_CTX_new(pkey, e)))
    return 0;
  if (pctx)
    *pctx= ctx->pctx;
  return 1;
}

static inline WOLFSSL_EVP_PKEY *wolfssl_ed25519_pkey(WOLFSSL_EVP_MD_CTX *ctx)
{
  if (ctx->pctx && ctx->pctx->pkey &&
      ctx->pctx->pkey->type == EVP_PKEY_ED25519)
    return ctx->pctx->pkey;
  return NULL;
}

static inline int wolfssl_DigestSignInit(WOLFSSL_EVP_MD_CTX *ctx,
                                         WOLFSSL_EVP_PKEY_CTX **pctx,
                                         const WOLFSSL_EVP_MD *md,
                                         WOLFSSL_ENGINE *e,
                                         WOLFSSL_EVP_PKEY *pkey)
{
  if (!pkey || pkey->type != EVP_PKEY_ED25519)
    return wolfSSL_EVP_DigestSignInit(ctx, pctx, md, e, pkey);
  return wolfssl_ed25519_init(ctx, pctx, e, pkey);
}

static inline int wolfssl_DigestSign(WOLFSSL_EVP_MD_CTX *ctx,
                                     unsigned char *sig, size_t *siglen,
                                     const unsigned char *tbs, size_t tbslen)
{
  WOLFSSL_EVP_PKEY *pkey= wolfssl_ed25519_pkey(ctx);
  word32 len= (word32)*siglen;
  if (!pkey)
    return wolfSSL_EVP_DigestSign(ctx, sig, siglen, tbs, tbslen);
  if (!sig)
  {
    *siglen= ED25519_SIG_SIZE;
    return 1;
  }
  if (wc_ed25519_sign_msg(tbs, (word32)tbslen, sig, &len, pkey->ed25519))
    return 0;
  *siglen= len;
  return 1;
}

static inline int wolfssl_DigestVerifyInit(WOLFSSL_EVP_MD_CTX *ctx,
                                           WOLFSSL_EVP_PKEY_CTX **pctx,
                                           const WOLFSSL_EVP_MD *md,
                                           WOLFSSL_ENGINE *e,
                                           WOLFSSL_EVP_PKEY *pkey)
{
  if (!pkey || pkey->type != EVP_PKEY_ED25519)
    return wolfSSL_EVP_DigestVerifyInit(ctx, pctx, md, e, pkey);
  return wolfssl_ed25519_init(ctx, pctx, e, pkey);
}

static inline int wolfssl_DigestVerify(WOLFSSL_EVP_MD_CTX *ctx,
                                       const unsigned char *sig, size_t siglen,
                                       const unsigned char *tbs, size_t tbslen)
{
  WOLFSSL_EVP_PKEY *pkey= wolfssl_ed25519_pkey(ctx);
  int verified= 0;
  if (!pkey)
    return wolfSSL_EVP_DigestVerify(ctx, sig, siglen, tbs, tbslen);
  if (wc_ed25519_verify_msg(sig, (word32)siglen, tbs, (word32)tbslen,
                            &verified, pkey->ed25519))
    return 0;
  return verified == 1;
}

static inline int wolfssl_PKEY_get_raw_public_key(const WOLFSSL_EVP_PKEY *pkey,
                                                  unsigned char *pub,
                                                  size_t *len)
{
  word32 l= (word32)*len;
  if (pkey->type != EVP_PKEY_ED25519 ||
      wc_ed25519_export_public(pkey->ed25519, pub, &l))
    return 0;
  *len= l;
  return 1;
}

#undef EVP_DigestSignInit
#define EVP_DigestSignInit wolfssl_DigestSignInit
#undef EVP_DigestSign
#define EVP_DigestSign wolfssl_DigestSign
#undef EVP_DigestVerifyInit
#define EVP_DigestVerifyInit wolfssl_DigestVerifyInit
#undef EVP_DigestVerify
#define EVP_DigestVerify wolfssl_DigestVerify
#define EVP_PKEY_get_raw_public_key wolfssl_PKEY_get_raw_public_key
#endif /* HAVE_WOLFSSL */

#endif /* WOLFSSL_ED25519_INCLUDED */
