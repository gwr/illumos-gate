/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source.  A copy of the CDDL is also available via the Internet at
 * http://www.illumos.org/license/CDDL.
 */

/*
 * Copyright 2023-2026 RackTop Systems, Inc.
 * Copyright 2026 Gernot Strasser
 */

/*
 * aes_modes_ktest -- kernel tests for the KCF modes fastpaths.
 *
 * Suite mac_layout: CMAC and GMAC over the input layouts SMB signing
 *   produces -- a 64-byte header followed by uio segments of arbitrary
 *   length, aligned and unaligned.  Each tag is computed one-shot over a
 *   contiguous buffer, one-shot over a CRYPTO_DATA_UIO input (the
 *   provider is then fed one call per iovec) and multi-part with one
 *   update per segment, each both with the modes fastpaths enabled and
 *   disabled; all must agree.  CMAC is additionally checked against the
 *   RFC 4493 test vectors.
 *
 * Suite output_segments: multi-part ECB, CBC, CTR and GCM encryption into
 *   a CRYPTO_DATA_UIO output of several iovecs, where later updates
 *   start at a cd_offset beyond the first iovec.  The fastpaths resolve
 *   cd_offset to the current iovec, so these updates are expected to
 *   take the fastpath; the result must match a one-shot encryption into
 *   a contiguous buffer.  Also unit-tests crypto_data_contig() directly.
 *
 * Suite ctr_output: CTR on its per-block path, where one call's output
 *   may span several iovecs (including empty ones), and multi-part CTR
 *   whose output starts at a nonzero cd_offset.
 *
 * Suite gcm_decrypt: GCM decryption writes plaintext before the tag has
 *   been checked.  In-place one-shot decryption (crypto_decrypt() with no
 *   output, as IPsec ESP does it) over mblk chains and uios at a nonzero
 *   offset; withdrawal of the plaintext when the tag does not verify
 *   (one-shot, single-part and the part written by final); one-shot and
 *   single-part output at a nonzero offset; rejection of ciphertext
 *   shorter than the tag and of in-place multi-part decryption; and,
 *   with a tag shorter than a block, updates whose input is split into
 *   segments, which must release exactly what an unsplit one does.
 *
 * Test triples:
 *   aes::mac_layout:<test>
 *   aes::output_segments:<test>
 *   aes::ctr_output:<test>
 *   aes::gcm_decrypt:<test>
 */

#include <sys/types.h>
#include <sys/kmem.h>
#include <sys/sysmacros.h>
#include <sys/sunddi.h>
#include <sys/uio.h>
#include <sys/stream.h>
#include <sys/crypto/api.h>
#include <sys/crypto/common.h>
#include <sys/crypto/impl.h>	/* crypto_{en,de}crypt_single() */
#include <sys/ktest.h>

#define	MK_KEY_LEN	16
#define	MK_BLOCK_LEN	16
#define	MK_MAC_LEN	16
#define	MK_GCM_IV_LEN	12
#define	MK_MAX_SEGS	8

/* Fastpath switches and the segment helper, from misc/kcf (modes.c). */
extern boolean_t ecb_fastpath_enabled;
extern boolean_t cbc_fastpath_enabled;
extern boolean_t ctr_fastpath_enabled;
extern boolean_t gcm_fastpath_enabled;
extern uint8_t *crypto_data_contig(crypto_data_t *, size_t *);

extern int aes_modes_ktest_register(ktest_module_hdl_t *);

/* RFC 4493 key and message. */
static const uint8_t mk_key[MK_KEY_LEN] = {
	0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6,
	0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c
};
static const uint8_t rfc4493_msg[64] = {
	0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96,
	0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a,
	0xae, 0x2d, 0x8a, 0x57, 0x1e, 0x03, 0xac, 0x9c,
	0x9e, 0xb7, 0x6f, 0xac, 0x45, 0xaf, 0x8e, 0x51,
	0x30, 0xc8, 0x1c, 0x46, 0xa3, 0x5c, 0xe4, 0x11,
	0xe5, 0xfb, 0xc1, 0x19, 0x1a, 0x0a, 0x52, 0xef,
	0xf6, 0x9f, 0x24, 0x45, 0xdf, 0x4f, 0x9b, 0x17,
	0xad, 0x2b, 0x41, 0x7b, 0xe6, 0x6c, 0x37, 0x10
};
static const struct {
	size_t		len;
	uint8_t		tag[MK_MAC_LEN];
} rfc4493_vec[] = {
	{ 0, { 0xbb, 0x1d, 0x69, 0x29, 0xe9, 0x59, 0x37, 0x28,
	    0x7f, 0xa3, 0x7d, 0x12, 0x9b, 0x75, 0x67, 0x46 } },
	{ 16, { 0x07, 0x0a, 0x16, 0xb4, 0x6b, 0x4d, 0x41, 0x44,
	    0xf7, 0x9b, 0xdd, 0x9d, 0xd0, 0x4a, 0x28, 0x7c } },
	{ 40, { 0xdf, 0xa6, 0x67, 0x47, 0xde, 0x9a, 0xe6, 0x30,
	    0x30, 0xca, 0x32, 0x61, 0x14, 0x97, 0xc8, 0x27 } },
	{ 64, { 0x51, 0xf0, 0xbe, 0xbf, 0x7e, 0x3b, 0x9d, 0x92,
	    0xfc, 0x49, 0x74, 0x17, 0x79, 0x36, 0x3c, 0xfe } },
};

static const uint8_t mk_iv[MK_BLOCK_LEN] = {
	0xca, 0xfe, 0xba, 0xbe, 0xfa, 0xce, 0xdb, 0xad,
	0xde, 0xca, 0xf8, 0x88, 0x00, 0x00, 0x00, 0x00
};

/*
 * SMB-signing-like input layouts: a 64-byte SMB2 header, then data
 * segments of assorted lengths.  A zero terminates each layout.
 */
static const size_t mac_layouts[][MK_MAX_SEGS] = {
	{ 64, 0 },
	{ 64, 4096, 0 },
	{ 64, 1000, 0 },
	{ 64, 4096, 4096, 0 },
	{ 64, 7, 4096, 333, 0 },
	{ 64, 1, 15, 17, 8192, 0 },
	{ 64, 4095, 4097, 16, 0 },
	{ 64, 48, 65536, 0 },
	{ 3, 61, 128, 1, 0 },
};

typedef enum { MK_CMAC, MK_GMAC } mk_mac_t;

static void
mk_key_init(crypto_key_t *key)
{
	key->ck_format = CRYPTO_KEY_RAW;
	key->ck_data = (void *)(uintptr_t)mk_key;
	key->ck_length = MK_KEY_LEN * 8;
}

static void
mk_raw(crypto_data_t *cd, void *buf, size_t len)
{
	bzero(cd, sizeof (*cd));
	cd->cd_format = CRYPTO_DATA_RAW;
	cd->cd_length = len;
	cd->cd_raw.iov_base = buf;
	cd->cd_raw.iov_len = len;
}

static int
mk_mac_mech(mk_mac_t which, crypto_mechanism_t *mech,
    CK_AES_GMAC_PARAMS *gp)
{
	if (which == MK_CMAC) {
		mech->cm_type = crypto_mech2id("CKM_AES_CMAC");
		mech->cm_param = NULL;
		mech->cm_param_len = 0;
	} else {
		mech->cm_type = crypto_mech2id("CKM_AES_GMAC");
		bzero(gp, sizeof (*gp));
		gp->pIv = (uchar_t *)(uintptr_t)mk_iv;
		mech->cm_param = (caddr_t)gp;
		mech->cm_param_len = sizeof (*gp);
	}
	return (mech->cm_type == CRYPTO_MECH_INVALID ? -1 : 0);
}

/*
 * Compute a MAC over `msg', laid out as the segments in `segs' (a zero
 * terminated list), in one of three ways:
 *   0: one-shot, contiguous RAW input
 *   1: one-shot, UIO input with one iovec per segment
 *   2: multi-part, one RAW update per segment
 */
static int
mk_mac(mk_mac_t which, int how, const uint8_t *msg, const size_t *segs,
    uint8_t *tag)
{
	crypto_mechanism_t mech;
	CK_AES_GMAC_PARAMS gp;
	crypto_key_t key;
	crypto_data_t in, mac;
	crypto_context_t cctx;
	iovec_t iov[MK_MAX_SEGS];
	uio_t uio;
	size_t total = 0, n = 0;
	int rv;

	while (n < MK_MAX_SEGS && segs[n] != 0)
		total += segs[n++];

	if (mk_mac_mech(which, &mech, &gp) != 0)
		return (CRYPTO_MECHANISM_INVALID);
	mk_key_init(&key);
	mk_raw(&mac, tag, MK_MAC_LEN);

	switch (how) {
	case 0:
		mk_raw(&in, (void *)msg, total);
		return (crypto_mac(&mech, &in, &key, NULL, &mac, NULL));

	case 1:
		for (size_t i = 0, off = 0; i < n; off += segs[i++]) {
			iov[i].iov_base = (caddr_t)msg + off;
			iov[i].iov_len = segs[i];
		}
		bzero(&uio, sizeof (uio));
		uio.uio_iov = iov;
		uio.uio_iovcnt = (int)n;
		uio.uio_segflg = UIO_SYSSPACE;
		uio.uio_resid = (ssize_t)total;
		bzero(&in, sizeof (in));
		in.cd_format = CRYPTO_DATA_UIO;
		in.cd_length = total;
		in.cd_uio = &uio;
		return (crypto_mac(&mech, &in, &key, NULL, &mac, NULL));

	default:
		if ((rv = crypto_mac_init(&mech, &key, NULL, &cctx, NULL)) !=
		    CRYPTO_SUCCESS)
			return (rv);
		for (size_t i = 0, off = 0; i < n; off += segs[i++]) {
			mk_raw(&in, (void *)(msg + off), segs[i]);
			if ((rv = crypto_mac_update(cctx, &in, NULL)) !=
			    CRYPTO_SUCCESS) {
				crypto_cancel_ctx(cctx);
				return (rv);
			}
		}
		return (crypto_mac_final(cctx, &mac, NULL));
	}
}

static void
mk_fill(uint8_t *buf, size_t len, uint32_t seed)
{
	for (size_t i = 0; i < len; i++) {
		seed = seed * 1103515245 + 12345;
		buf[i] = (uint8_t)(seed >> 16);
	}
}

static void
mac_layout_common(ktest_ctx_hdl_t *ctx, mk_mac_t which)
{
	boolean_t *fast = (which == MK_CMAC) ? &cbc_fastpath_enabled :
	    &gcm_fastpath_enabled;
	boolean_t saved = *fast;
	const char *name = (which == MK_CMAC) ? "CMAC" : "GMAC";
	uint8_t ref[MK_MAC_LEN], tag[MK_MAC_LEN];
	size_t maxlen = 0;
	uint8_t *msg;

	for (size_t l = 0; l < ARRAY_SIZE(mac_layouts); l++) {
		size_t t = 0;
		for (size_t i = 0; i < MK_MAX_SEGS && mac_layouts[l][i]; i++)
			t += mac_layouts[l][i];
		maxlen = MAX(maxlen, t);
	}
	msg = kmem_alloc(maxlen, KM_SLEEP);
	mk_fill(msg, maxlen, 0x5eed);

	for (size_t l = 0; l < ARRAY_SIZE(mac_layouts); l++) {
		/* Reference: contiguous one-shot, per-block path. */
		*fast = B_FALSE;
		int rv = mk_mac(which, 0, msg, mac_layouts[l], ref);
		*fast = saved;
		if (rv != CRYPTO_SUCCESS) {
			KT_ERROR(ctx, "%s layout %zu: reference failed: 0x%x",
			    name, l, rv);
			goto out;
		}

		for (int f = 0; f < 2; f++) {
			for (int how = 0; how < 3; how++) {
				*fast = (f != 0);
				rv = mk_mac(which, how, msg, mac_layouts[l],
				    tag);
				*fast = saved;
				if (rv != CRYPTO_SUCCESS) {
					KT_ERROR(ctx, "%s layout %zu fast=%d "
					    "how=%d: failed: 0x%x", name, l,
					    f, how, rv);
					goto out;
				}
				if (bcmp(tag, ref, MK_MAC_LEN) != 0) {
					KT_FAIL(ctx, "%s layout %zu fast=%d "
					    "how=%d: tag mismatch", name, l,
					    f, how);
					goto out;
				}
			}
		}
	}
	KT_PASS(ctx);
out:
	*fast = saved;
	kmem_free(msg, maxlen);
}

/*
 * CMAC over SMB-like layouts: fastpath and per-block path, contiguous,
 * uio and multi-part input must all give the same tag.
 */
static void
cmac_layout_test(ktest_ctx_hdl_t *ctx)
{
	mac_layout_common(ctx, MK_CMAC);
}

/* As above, for GMAC (SMB 3.1.1 AES-GMAC signing). */
static void
gmac_layout_test(ktest_ctx_hdl_t *ctx)
{
	mac_layout_common(ctx, MK_GMAC);
}

/* RFC 4493 known answers, every split of the message into two parts. */
static void
cmac_rfc4493_test(ktest_ctx_hdl_t *ctx)
{
	boolean_t saved = cbc_fastpath_enabled;
	uint8_t tag[MK_MAC_LEN];

	for (size_t v = 0; v < ARRAY_SIZE(rfc4493_vec); v++) {
		size_t len = rfc4493_vec[v].len;

		for (size_t cut = 0; cut <= len; cut++) {
			size_t segs[3] = { 0, 0, 0 };
			size_t n = 0;
			int rv;

			if (cut != 0)
				segs[n++] = cut;
			if (len - cut != 0)
				segs[n++] = len - cut;
			for (int f = 0; f < 2; f++) {
				cbc_fastpath_enabled = (f != 0);
				rv = mk_mac(MK_CMAC, n == 0 ? 0 : 2,
				    rfc4493_msg, segs, tag);
				cbc_fastpath_enabled = saved;
				if (rv != CRYPTO_SUCCESS) {
					KT_ERROR(ctx, "len %zu cut %zu: 0x%x",
					    len, cut, rv);
					return;
				}
				if (bcmp(tag, rfc4493_vec[v].tag,
				    MK_MAC_LEN) != 0) {
					KT_FAIL(ctx, "len %zu cut %zu fast=%d: "
					    "tag mismatch", len, cut, f);
					return;
				}
			}
		}
	}
	KT_PASS(ctx);
}

/*
 * Output-segment layouts.  The input is split the same way, so each
 * provider call writes exactly one output segment and every call after
 * the first starts at a cd_offset at the start of a later iovec.  GCM
 * writes its tag into one more 16-byte iovec, like the ZFS cipher uio.
 */
static const size_t seg_layouts[][MK_MAX_SEGS] = {
	{ 4096, 4096, 0 },
	{ 1024, 3072, 4096, 0 },
	{ 16, 4080, 4096, 0 },
	{ 16, 16, 16, 8144, 0 },
};

typedef enum { MK_ECB, MK_CBC, MK_CTR, MK_GCM, MK_NCIPHERS } mk_cipher_t;
static const char *mk_cipher_name[] = { "ECB", "CBC", "CTR", "GCM" };

static int
mk_cipher_mech(mk_cipher_t c, crypto_mechanism_t *mech,
    CK_AES_CTR_PARAMS *ctrp, CK_AES_GCM_PARAMS *gcmp)
{
	mech->cm_param = NULL;
	mech->cm_param_len = 0;
	switch (c) {
	case MK_ECB:
		mech->cm_type = crypto_mech2id("CKM_AES_ECB");
		break;
	case MK_CBC:
		mech->cm_type = crypto_mech2id("CKM_AES_CBC");
		mech->cm_param = (caddr_t)mk_iv;
		mech->cm_param_len = MK_BLOCK_LEN;
		break;
	case MK_CTR:
		mech->cm_type = crypto_mech2id("CKM_AES_CTR");
		bzero(ctrp, sizeof (*ctrp));
		ctrp->ulCounterBits = 64;
		bcopy(mk_iv, ctrp->cb, MK_BLOCK_LEN);
		mech->cm_param = (caddr_t)ctrp;
		mech->cm_param_len = sizeof (*ctrp);
		break;
	default:
		mech->cm_type = crypto_mech2id("CKM_AES_GCM");
		bzero(gcmp, sizeof (*gcmp));
		gcmp->pIv = (uchar_t *)(uintptr_t)mk_iv;
		gcmp->ulIvLen = MK_GCM_IV_LEN;
		gcmp->ulIvBits = MK_GCM_IV_LEN * 8;
		gcmp->ulTagBits = MK_MAC_LEN * 8;
		mech->cm_param = (caddr_t)gcmp;
		mech->cm_param_len = sizeof (*gcmp);
		break;
	}
	return (mech->cm_type == CRYPTO_MECH_INVALID ? -1 : 0);
}

/*
 * Encrypt `len' bytes of `pt' into a UIO laid out as `segs' (plus a
 * 16-byte tag iovec for GCM) and compare with the one-shot contiguous
 * encryption in `ref'.  With `atomic', this is a single crypto_encrypt()
 * whose input is a UIO segmented like the output, which the provider
 * processes one input iovec at a time with cd_offset accumulating across
 * the calls (the ZFS and SMB3 shape).  Otherwise it is multi-part, one
 * crypto_encrypt_update() per segment.
 */
static boolean_t
mk_seg_one(ktest_ctx_hdl_t *ctx, mk_cipher_t c, const size_t *segs,
    const uint8_t *pt, size_t len, const uint8_t *ref, size_t ref_len,
    boolean_t atomic)
{
	crypto_mechanism_t mech;
	CK_AES_CTR_PARAMS ctrp;
	CK_AES_GCM_PARAMS gcmp;
	crypto_key_t key;
	crypto_context_t cctx;
	crypto_data_t in, out;
	iovec_t iov[MK_MAX_SEGS + 1], iniov[MK_MAX_SEGS];
	uint8_t *seg[MK_MAX_SEGS + 1];
	uio_t uio, inuio;
	size_t n = 0, written = 0, off = 0;
	boolean_t ok = B_FALSE;
	int rv;

	while (n < MK_MAX_SEGS && segs[n] != 0) {
		seg[n] = kmem_zalloc(segs[n], KM_SLEEP);
		iov[n].iov_base = (caddr_t)seg[n];
		iov[n].iov_len = segs[n];
		n++;
	}
	if (c == MK_GCM) {
		seg[n] = kmem_zalloc(MK_MAC_LEN, KM_SLEEP);
		iov[n].iov_base = (caddr_t)seg[n];
		iov[n].iov_len = MK_MAC_LEN;
		n++;
	}
	bzero(&uio, sizeof (uio));
	uio.uio_iov = iov;
	uio.uio_iovcnt = (int)n;
	uio.uio_segflg = UIO_SYSSPACE;
	uio.uio_resid = (ssize_t)ref_len;
	bzero(&out, sizeof (out));
	out.cd_format = CRYPTO_DATA_UIO;
	out.cd_uio = &uio;

	(void) mk_cipher_mech(c, &mech, &ctrp, &gcmp);
	mk_key_init(&key);

	if (atomic) {
		size_t nin = 0;

		for (; nin < MK_MAX_SEGS && segs[nin] != 0; nin++) {
			iniov[nin].iov_base = (caddr_t)pt + off;
			iniov[nin].iov_len = segs[nin];
			off += segs[nin];
		}
		bzero(&inuio, sizeof (inuio));
		inuio.uio_iov = iniov;
		inuio.uio_iovcnt = (int)nin;
		inuio.uio_segflg = UIO_SYSSPACE;
		inuio.uio_resid = (ssize_t)len;
		bzero(&in, sizeof (in));
		in.cd_format = CRYPTO_DATA_UIO;
		in.cd_length = len;
		in.cd_uio = &inuio;
		out.cd_offset = 0;
		out.cd_length = ref_len;
		if ((rv = crypto_encrypt(&mech, &in, &key, NULL, &out,
		    NULL)) != CRYPTO_SUCCESS) {
			KT_ERROR(ctx, "%s: crypto_encrypt: 0x%x",
			    mk_cipher_name[c], rv);
			goto out;
		}
		written = out.cd_length;
		goto check;
	}

	if ((rv = crypto_encrypt_init(&mech, &key, NULL, &cctx, NULL)) !=
	    CRYPTO_SUCCESS) {
		KT_ERROR(ctx, "%s: crypto_encrypt_init: 0x%x",
		    mk_cipher_name[c], rv);
		goto out;
	}
	for (size_t i = 0; i < MK_MAX_SEGS && segs[i] != 0; i++) {
		mk_raw(&in, (void *)(pt + off), segs[i]);
		out.cd_offset = written;
		out.cd_length = ref_len - written;
		if ((rv = crypto_encrypt_update(cctx, &in, &out, NULL)) !=
		    CRYPTO_SUCCESS) {
			KT_ERROR(ctx, "%s: update %zu: 0x%x",
			    mk_cipher_name[c], i, rv);
			crypto_cancel_ctx(cctx);
			goto out;
		}
		written += out.cd_length;
		off += segs[i];
	}
	out.cd_offset = written;
	out.cd_length = ref_len - written;
	if ((rv = crypto_encrypt_final(cctx, &out, NULL)) != CRYPTO_SUCCESS) {
		KT_ERROR(ctx, "%s: final: 0x%x", mk_cipher_name[c], rv);
		goto out;
	}
	written += out.cd_length;
check:
	if (written != ref_len || off != len) {
		KT_FAIL(ctx, "%s: wrote %zu bytes, expected %zu",
		    mk_cipher_name[c], written, ref_len);
		goto out;
	}
	off = 0;
	for (size_t i = 0; i < n; off += iov[i++].iov_len) {
		if (bcmp(seg[i], ref + off, iov[i].iov_len) != 0) {
			KT_FAIL(ctx, "%s: mismatch in iovec %zu",
			    mk_cipher_name[c], i);
			goto out;
		}
	}
	ok = B_TRUE;
out:
	for (size_t i = 0; i < n; i++)
		kmem_free(seg[i], iov[i].iov_len);
	return (ok);
}

static void
uio_continuation_test(ktest_ctx_hdl_t *ctx)
{
	const size_t len = 8192;
	uint8_t *pt = kmem_alloc(len, KM_SLEEP);
	uint8_t *ref = kmem_alloc(len + MK_MAC_LEN, KM_SLEEP);
	boolean_t sv[4] = { ecb_fastpath_enabled, cbc_fastpath_enabled,
	    ctr_fastpath_enabled, gcm_fastpath_enabled };

	mk_fill(pt, len, 0xc0ffee);

	for (mk_cipher_t c = MK_ECB; c < MK_NCIPHERS; c++) {
		crypto_mechanism_t mech;
		CK_AES_CTR_PARAMS ctrp;
		CK_AES_GCM_PARAMS gcmp;
		crypto_key_t key;
		crypto_data_t in, out;
		size_t ref_len = len + (c == MK_GCM ? MK_MAC_LEN : 0);
		int rv;

		if (mk_cipher_mech(c, &mech, &ctrp, &gcmp) != 0) {
			KT_ERROR(ctx, "%s not available", mk_cipher_name[c]);
			goto out;
		}
		mk_key_init(&key);
		mk_raw(&in, pt, len);
		mk_raw(&out, ref, ref_len);
		if ((rv = crypto_encrypt(&mech, &in, &key, NULL, &out,
		    NULL)) != CRYPTO_SUCCESS) {
			KT_ERROR(ctx, "%s: crypto_encrypt: 0x%x",
			    mk_cipher_name[c], rv);
			goto out;
		}

		for (size_t l = 0; l < ARRAY_SIZE(seg_layouts); l++) {
			for (int f = 0; f < 4; f++) {
				boolean_t atomic = (f & 2) != 0;
				boolean_t ok;

				ecb_fastpath_enabled = cbc_fastpath_enabled =
				    ctr_fastpath_enabled =
				    gcm_fastpath_enabled = (f & 1) != 0;
				ok = mk_seg_one(ctx, c, seg_layouts[l], pt, len,
				    ref, ref_len, atomic);
				ecb_fastpath_enabled = sv[0];
				cbc_fastpath_enabled = sv[1];
				ctr_fastpath_enabled = sv[2];
				gcm_fastpath_enabled = sv[3];
				if (!ok) {
					ktest_msg_prepend(ctx,
					    "layout %zu fast=%d atomic=%d: ", l,
					    f & 1, atomic);
					goto out;
				}
			}
		}
	}
	KT_PASS(ctx);
out:
	kmem_free(pt, len);
	kmem_free(ref, len + MK_MAC_LEN);
}

/* crypto_data_contig(): resolve cd_offset to the current segment. */
static void
contig_helper_test(ktest_ctx_hdl_t *ctx)
{
	static const size_t lens[] = { 32, 0, 48, 16 };
	static const struct {
		off_t	off;
		int	seg;		/* -1: none */
		size_t	segoff;
		size_t	avail;
	} cases[] = {
		{ 0, 0, 0, 32 }, { 31, 0, 31, 1 }, { 32, 2, 0, 48 },
		{ 79, 2, 47, 1 }, { 80, 3, 0, 16 }, { 95, 3, 15, 1 },
		{ 96, -1, 0, 0 }, { 4096, -1, 0, 0 }, { -1, -1, 0, 0 },
	};
	uint8_t buf[96 + 1];
	uint8_t *base[ARRAY_SIZE(lens)];
	iovec_t iov[ARRAY_SIZE(lens)];
	mblk_t mb[ARRAY_SIZE(lens)];
	uio_t uio;
	crypto_data_t cd;
	size_t pos = 0, avail;
	uint8_t *p;

	bzero(mb, sizeof (mb));
	for (size_t i = 0; i < ARRAY_SIZE(lens); i++) {
		base[i] = &buf[pos];
		iov[i].iov_base = (caddr_t)base[i];
		iov[i].iov_len = lens[i];
		mb[i].b_rptr = base[i];
		mb[i].b_wptr = base[i] + lens[i];
		mb[i].b_cont = (i + 1 < ARRAY_SIZE(lens)) ? &mb[i + 1] : NULL;
		pos += lens[i];
	}
	bzero(&uio, sizeof (uio));
	uio.uio_iov = iov;
	uio.uio_iovcnt = ARRAY_SIZE(lens);

	for (int fmt = CRYPTO_DATA_UIO; fmt <= CRYPTO_DATA_MBLK; fmt++) {
		bzero(&cd, sizeof (cd));
		cd.cd_format = fmt;
		if (fmt == CRYPTO_DATA_UIO)
			cd.cd_uio = &uio;
		else
			cd.cd_mp = &mb[0];
		for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
			uint8_t *want = (cases[i].seg < 0) ? NULL :
			    base[cases[i].seg] + cases[i].segoff;

			cd.cd_offset = cases[i].off;
			p = crypto_data_contig(&cd, &avail);
			if (p != want || avail != cases[i].avail) {
				KT_FAIL(ctx, "fmt %d offset %lld: got %p/%zu, "
				    "expected %p/%zu", fmt,
				    (longlong_t)cases[i].off, p, avail, want,
				    cases[i].avail);
				return;
			}
		}
	}

	mk_raw(&cd, buf, 40);
	cd.cd_offset = 8;
	p = crypto_data_contig(&cd, &avail);
	if (p != &buf[8] || avail != 32) {
		KT_FAIL(ctx, "RAW offset 8: got %p/%zu", p, avail);
		return;
	}
	cd.cd_offset = 40;
	p = crypto_data_contig(&cd, &avail);
	if (p != NULL || avail != 0) {
		KT_FAIL(ctx, "RAW offset 40: got %p/%zu", p, avail);
		return;
	}
	if (crypto_data_contig(NULL, &avail) != NULL) {
		KT_FAIL(ctx, "NULL crypto_data_t: got non-NULL");
		return;
	}
	KT_PASS(ctx);
}

/*
 * Encrypt `len' bytes of `pt' with AES-CTR into a UIO of `nseg'
 * segments of the given lengths, starting at output offset `start'.
 * The input is fed in pieces of the lengths in `chunks' (zero
 * terminated): multi-part, one update per piece, or with `atomic' one
 * crypto_encrypt() over a UIO input split the same way.  The output
 * must equal `ref' and the bytes before `start' and after the output
 * must be untouched.
 */
static boolean_t
ctr_out_one(ktest_ctx_hdl_t *ctx, const size_t *seglens, size_t nseg,
    size_t start, const size_t *chunks, boolean_t atomic,
    const uint8_t *pt, const uint8_t *ref, size_t len)
{
	crypto_mechanism_t mech;
	CK_AES_CTR_PARAMS ctrp;
	CK_AES_GCM_PARAMS gcmp;
	crypto_key_t key;
	crypto_context_t cctx;
	crypto_data_t in, out;
	iovec_t iov[MK_MAX_SEGS], iniov[MK_MAX_SEGS];
	uio_t uio, inuio;
	uint8_t *buf;
	size_t total = 0, written = 0, off = 0, n = 0;
	boolean_t ok = B_FALSE;
	int rv;

	for (size_t i = 0; i < nseg; i++)
		total += seglens[i];
	buf = kmem_alloc(total, KM_SLEEP);
	for (size_t i = 0; i < total; i++)
		buf[i] = 0xa5;
	for (size_t i = 0, p = 0; i < nseg; p += seglens[i++]) {
		iov[i].iov_base = (caddr_t)buf + p;
		iov[i].iov_len = seglens[i];
	}
	bzero(&uio, sizeof (uio));
	uio.uio_iov = iov;
	uio.uio_iovcnt = (int)nseg;
	uio.uio_segflg = UIO_SYSSPACE;
	uio.uio_resid = (ssize_t)total;
	bzero(&out, sizeof (out));
	out.cd_format = CRYPTO_DATA_UIO;
	out.cd_uio = &uio;

	(void) mk_cipher_mech(MK_CTR, &mech, &ctrp, &gcmp);
	mk_key_init(&key);

	if (atomic) {
		for (; n < MK_MAX_SEGS && chunks[n] != 0; n++) {
			iniov[n].iov_base = (caddr_t)pt + off;
			iniov[n].iov_len = chunks[n];
			off += chunks[n];
		}
		bzero(&inuio, sizeof (inuio));
		inuio.uio_iov = iniov;
		inuio.uio_iovcnt = (int)n;
		inuio.uio_segflg = UIO_SYSSPACE;
		inuio.uio_resid = (ssize_t)len;
		bzero(&in, sizeof (in));
		in.cd_format = CRYPTO_DATA_UIO;
		in.cd_length = len;
		in.cd_uio = &inuio;
		out.cd_offset = start;
		out.cd_length = len;
		if ((rv = crypto_encrypt(&mech, &in, &key, NULL, &out,
		    NULL)) != CRYPTO_SUCCESS) {
			KT_FAIL(ctx, "crypto_encrypt: 0x%x", rv);
			goto out;
		}
		written = out.cd_length;
	} else {
		if ((rv = crypto_encrypt_init(&mech, &key, NULL, &cctx,
		    NULL)) != CRYPTO_SUCCESS) {
			KT_ERROR(ctx, "crypto_encrypt_init: 0x%x", rv);
			goto out;
		}
		for (; n < MK_MAX_SEGS && chunks[n] != 0; n++) {
			mk_raw(&in, (void *)(pt + off), chunks[n]);
			out.cd_offset = start + written;
			out.cd_length = len - written;
			if ((rv = crypto_encrypt_update(cctx, &in, &out,
			    NULL)) != CRYPTO_SUCCESS) {
				KT_FAIL(ctx, "update %zu at offset %zu: 0x%x",
				    n, start + written, rv);
				crypto_cancel_ctx(cctx);
				goto out;
			}
			written += out.cd_length;
			off += chunks[n];
		}
		out.cd_offset = start + written;
		out.cd_length = len - written;
		if ((rv = crypto_encrypt_final(cctx, &out, NULL)) !=
		    CRYPTO_SUCCESS) {
			KT_FAIL(ctx, "final: 0x%x", rv);
			goto out;
		}
		written += out.cd_length;
	}

	if (written != len || off != len) {
		KT_FAIL(ctx, "wrote %zu bytes, expected %zu", written, len);
		goto out;
	}
	for (size_t i = 0; i < total; i++) {
		uint8_t want = (i >= start && i < start + len) ?
		    ref[i - start] : 0xa5;

		if (buf[i] != want) {
			KT_FAIL(ctx, "byte %zu: got 0x%02x, expected 0x%02x%s",
			    i, buf[i], want, (i >= start && i < start + len) ?
			    "" : " (outside the output)");
			goto out;
		}
	}
	ok = B_TRUE;
out:
	kmem_free(buf, total);
	return (ok);
}

/*
 * CTR output that spans segments, written by the per-block path (and,
 * with the fastpath on, by the fastpath where a whole aligned piece
 * fits one segment), multi-part and atomic, starting at offset 0 and
 * at a nonzero offset.
 */
static void
ctr_output_test(ktest_ctx_hdl_t *ctx)
{
	static const size_t seglens[] = { 40, 0, 23, 160, 1, 300, 0, 100 };
	static const size_t chunk_sets[][MK_MAX_SEGS] = {
		{ 600, 0 },
		{ 33, 200, 7, 160, 200, 0 },
		{ 16, 16, 64, 1, 503, 0 },
		{ 1, 1, 1, 1, 596, 0 },
	};
	static const size_t starts[] = { 0, 3, 16, 24 };
	const size_t len = 600;
	boolean_t saved = ctr_fastpath_enabled;
	crypto_mechanism_t mech;
	CK_AES_CTR_PARAMS ctrp;
	CK_AES_GCM_PARAMS gcmp;
	crypto_key_t key;
	crypto_data_t in, out;
	uint8_t *pt = kmem_alloc(len, KM_SLEEP);
	uint8_t *ref = kmem_alloc(len, KM_SLEEP);
	int rv;

	mk_fill(pt, len, 0xc7c7);
	if (mk_cipher_mech(MK_CTR, &mech, &ctrp, &gcmp) != 0) {
		KT_ERROR(ctx, "CKM_AES_CTR not available");
		goto out;
	}
	mk_key_init(&key);
	mk_raw(&in, pt, len);
	mk_raw(&out, ref, len);
	if ((rv = crypto_encrypt(&mech, &in, &key, NULL, &out, NULL)) !=
	    CRYPTO_SUCCESS) {
		KT_ERROR(ctx, "crypto_encrypt: 0x%x", rv);
		goto out;
	}

	for (size_t s = 0; s < ARRAY_SIZE(starts); s++) {
		for (size_t c = 0; c < ARRAY_SIZE(chunk_sets); c++) {
			for (int f = 0; f < 4; f++) {
				boolean_t atomic = (f & 2) != 0;
				boolean_t ok;

				ctr_fastpath_enabled = (f & 1) != 0;
				ok = ctr_out_one(ctx, seglens,
				    ARRAY_SIZE(seglens), starts[s],
				    chunk_sets[c], atomic, pt, ref, len);
				ctr_fastpath_enabled = saved;
				if (!ok) {
					ktest_msg_prepend(ctx, "start %zu "
					    "chunks %zu fast=%d atomic=%d: ",
					    starts[s], c, f & 1, atomic);
					goto out;
				}
			}
		}
	}
	KT_PASS(ctx);
out:
	ctr_fastpath_enabled = saved;
	kmem_free(pt, len);
	kmem_free(ref, len);
}

/*
 * GCM test case 4 from McGrew and Viega, "The Galois/Counter Mode of
 * Operation (GCM)": 60 bytes of plaintext and 20 bytes of AAD.
 */
static const uint8_t gd_key[16] = {
	0xfe, 0xff, 0xe9, 0x92, 0x86, 0x65, 0x73, 0x1c,
	0x6d, 0x6a, 0x8f, 0x94, 0x67, 0x30, 0x83, 0x08
};
static const uint8_t gd_iv[MK_GCM_IV_LEN] = {
	0xca, 0xfe, 0xba, 0xbe, 0xfa, 0xce, 0xdb, 0xad,
	0xde, 0xca, 0xf8, 0x88
};
static const uint8_t gd_aad[20] = {
	0xfe, 0xed, 0xfa, 0xce, 0xde, 0xad, 0xbe, 0xef,
	0xfe, 0xed, 0xfa, 0xce, 0xde, 0xad, 0xbe, 0xef,
	0xab, 0xad, 0xda, 0xd2
};
static const uint8_t gd_pt[60] = {
	0xd9, 0x31, 0x32, 0x25, 0xf8, 0x84, 0x06, 0xe5,
	0xa5, 0x59, 0x09, 0xc5, 0xaf, 0xf5, 0x26, 0x9a,
	0x86, 0xa7, 0xa9, 0x53, 0x15, 0x34, 0xf7, 0xda,
	0x2e, 0x4c, 0x30, 0x3d, 0x8a, 0x31, 0x8a, 0x72,
	0x1c, 0x3c, 0x0c, 0x95, 0x95, 0x68, 0x09, 0x53,
	0x2f, 0xcf, 0x0e, 0x24, 0x49, 0xa6, 0xb5, 0x25,
	0xb1, 0x6a, 0xed, 0xf5, 0xaa, 0x0d, 0xe6, 0x57,
	0xba, 0x63, 0x7b, 0x39
};
static const uint8_t gd_ct[60 + MK_MAC_LEN] = {
	0x42, 0x83, 0x1e, 0xc2, 0x21, 0x77, 0x74, 0x24,
	0x4b, 0x72, 0x21, 0xb7, 0x84, 0xd0, 0xd4, 0x9c,
	0xe3, 0xaa, 0x21, 0x2f, 0x2c, 0x02, 0xa4, 0xe0,
	0x35, 0xc1, 0x7e, 0x23, 0x29, 0xac, 0xa1, 0x2e,
	0x21, 0xd5, 0x14, 0xb2, 0x54, 0x66, 0x93, 0x1c,
	0x7d, 0x8f, 0x6a, 0x5a, 0xac, 0x84, 0xaa, 0x05,
	0x1b, 0xa3, 0x0b, 0x39, 0x6a, 0x0a, 0xac, 0x97,
	0x3d, 0x58, 0xe0, 0x91,
	/* tag */
	0x5b, 0xc9, 0x4f, 0xbc, 0x32, 0x21, 0xa5, 0xdb,
	0x94, 0xfa, 0xe9, 0x5a, 0xe7, 0x12, 0x1a, 0x47
};

static void
gd_fill(uint8_t *buf, size_t len)
{
	for (size_t i = 0; i < len; i++)
		buf[i] = 0xa5;
}

#define	GD_PTLEN	(sizeof (gd_pt))
#define	GD_CTLEN	(sizeof (gd_ct))
#define	GD_FILL		0xa5

static CK_AES_GCM_PARAMS gd_params;
static crypto_mechanism_t gd_mech;
static crypto_key_t gd_ckey;

static int
gd_init(void)
{
	gd_params.pIv = (uchar_t *)(uintptr_t)gd_iv;
	gd_params.ulIvLen = MK_GCM_IV_LEN;
	gd_params.ulIvBits = MK_GCM_IV_LEN * 8;
	gd_params.pAAD = (uchar_t *)(uintptr_t)gd_aad;
	gd_params.ulAADLen = sizeof (gd_aad);
	gd_params.ulTagBits = MK_MAC_LEN * 8;
	gd_mech.cm_type = crypto_mech2id("CKM_AES_GCM");
	gd_mech.cm_param = (caddr_t)&gd_params;
	gd_mech.cm_param_len = sizeof (gd_params);
	gd_ckey.ck_format = CRYPTO_KEY_RAW;
	gd_ckey.ck_data = (void *)(uintptr_t)gd_key;
	gd_ckey.ck_length = sizeof (gd_key) * 8;
	return (gd_mech.cm_type == CRYPTO_MECH_INVALID ? -1 : 0);
}

/*
 * A buffer of `total' bytes laid out as a uio or an mblk chain whose
 * segments end at the offsets in `cuts' (zero terminated).
 */
typedef struct {
	crypto_data_t	cd;
	uio_t		uio;
	iovec_t		iov[MK_MAX_SEGS];
	mblk_t		mb[MK_MAX_SEGS];
} gd_obj_t;

static void
gd_obj(gd_obj_t *o, int fmt, uint8_t *buf, size_t total, const size_t *cuts,
    off_t off, size_t len)
{
	size_t start = 0;
	int n = 0;

	bzero(o, sizeof (*o));
	for (int i = 0; n < MK_MAX_SEGS - 1 && cuts[i] != 0; i++) {
		o->iov[n].iov_base = (caddr_t)buf + start;
		o->iov[n].iov_len = cuts[i] - start;
		start = cuts[i];
		n++;
	}
	o->iov[n].iov_base = (caddr_t)buf + start;
	o->iov[n].iov_len = total - start;
	n++;
	for (int i = 0; i < n; i++) {
		o->mb[i].b_rptr = (uchar_t *)o->iov[i].iov_base;
		o->mb[i].b_wptr = o->mb[i].b_rptr + o->iov[i].iov_len;
		o->mb[i].b_cont = (i + 1 < n) ? &o->mb[i + 1] : NULL;
	}
	o->uio.uio_iov = o->iov;
	o->uio.uio_iovcnt = n;
	o->uio.uio_segflg = UIO_SYSSPACE;
	o->uio.uio_resid = (ssize_t)total;
	o->cd.cd_format = fmt;
	o->cd.cd_offset = off;
	o->cd.cd_length = len;
	if (fmt == CRYPTO_DATA_RAW) {
		o->cd.cd_raw.iov_base = (char *)buf;
		o->cd.cd_raw.iov_len = total;
	} else if (fmt == CRYPTO_DATA_UIO) {
		o->cd.cd_uio = &o->uio;
	} else {
		o->cd.cd_mp = &o->mb[0];
	}
}

/*
 * Check buf[0, total): [off, off + len) must hold `want' (or, with
 * want == NULL, zeros) and everything else `fill'.
 */
static boolean_t
gd_check(ktest_ctx_hdl_t *ctx, const char *what, const uint8_t *buf,
    size_t total, size_t off, size_t len, const uint8_t *want, uint8_t fill)
{
	for (size_t i = 0; i < total; i++) {
		uint8_t exp;

		if (i >= off && i < off + len)
			exp = (want == NULL) ? 0 : want[i - off];
		else
			exp = fill;
		if (buf[i] != exp) {
			KT_FAIL(ctx, "%s: byte %zu is 0x%02x, expected 0x%02x",
			    what, i, buf[i], exp);
			return (B_FALSE);
		}
	}
	return (B_TRUE);
}

/* Segment layouts for an ESP-like buffer: a 16-byte header, then data. */
static const size_t gd_cuts[][MK_MAX_SEGS] = {
	{ 0 },
	{ 16, 0 },
	{ 40, 0 },
	{ 16, 33, 64, 0 },
	{ 24, 47, 0 },
};
#define	GD_HDR		16
#define	GD_TOTAL	(GD_HDR + GD_CTLEN)

/*
 * In-place one-shot decryption, the way IPsec ESP does it: crypto_decrypt()
 * with no output, over an mblk chain or uio with the ciphertext after a
 * header.  Then the same with a corrupted tag: CRYPTO_INVALID_MAC, and no
 * plaintext left behind.
 */
static void
gcm_inplace_test(ktest_ctx_hdl_t *ctx)
{
	uint8_t buf[GD_TOTAL];
	gd_obj_t o;
	int rv;

	if (gd_init() != 0) {
		KT_ERROR(ctx, "CKM_AES_GCM not available");
		return;
	}

	for (int fmt = CRYPTO_DATA_RAW; fmt <= CRYPTO_DATA_MBLK; fmt++) {
		for (size_t l = 0; l < ARRAY_SIZE(gd_cuts); l++) {
			for (int bad = 0; bad < 2; bad++) {
				if (fmt == CRYPTO_DATA_RAW && l != 0)
					continue;
				gd_fill(buf, GD_HDR);
				bcopy(gd_ct, buf + GD_HDR, GD_CTLEN);
				if (bad)
					buf[GD_HDR + GD_PTLEN + 3] ^= 0x10;
				gd_obj(&o, fmt, buf, GD_TOTAL, gd_cuts[l],
				    GD_HDR, GD_CTLEN);

				rv = crypto_decrypt(&gd_mech, &o.cd, &gd_ckey,
				    NULL, NULL, NULL);
				if (rv != (bad ? CRYPTO_INVALID_MAC :
				    CRYPTO_SUCCESS)) {
					KT_FAIL(ctx, "fmt %d layout %zu bad "
					    "%d: crypto_decrypt: 0x%x", fmt, l,
					    bad, rv);
					return;
				}
				if (!gd_check(ctx, "in place", buf,
				    GD_HDR + GD_PTLEN, GD_HDR, GD_PTLEN,
				    bad ? NULL : gd_pt, GD_FILL)) {
					ktest_msg_prepend(ctx, "fmt %d "
					    "layout %zu bad %d: ", fmt, l, bad);
					return;
				}
			}
		}
	}
	KT_PASS(ctx);
}

/*
 * Decryption into a separate output at a nonzero offset, one-shot
 * (crypto_decrypt()) and single-part (crypto_decrypt_single()), with a
 * good and a corrupted tag.  On failure the plaintext area must be zero
 * and nothing around it touched.
 */
static void
gcm_wipe_test(ktest_ctx_hdl_t *ctx)
{
	const size_t off = 7, total = off + GD_PTLEN + 24;
	uint8_t ct[GD_CTLEN], out[7 + 60 + 24];
	crypto_context_t cctx;
	gd_obj_t in, o;
	int rv;

	if (gd_init() != 0) {
		KT_ERROR(ctx, "CKM_AES_GCM not available");
		return;
	}

	for (int single = 0; single < 2; single++) {
		for (int fmt = CRYPTO_DATA_RAW; fmt <= CRYPTO_DATA_MBLK;
		    fmt++) {
			for (int bad = 0; bad < 2; bad++) {
				bcopy(gd_ct, ct, GD_CTLEN);
				if (bad)
					ct[GD_PTLEN + 9] ^= 0x01;
				gd_fill(out, total);
				gd_obj(&in, CRYPTO_DATA_RAW, ct, GD_CTLEN,
				    gd_cuts[0], 0, GD_CTLEN);
				gd_obj(&o, fmt, out, total, gd_cuts[3], off,
				    total - off);

				if (single) {
					rv = crypto_decrypt_init(&gd_mech,
					    &gd_ckey, NULL, &cctx, NULL);
					if (rv != CRYPTO_SUCCESS) {
						KT_ERROR(ctx, "init: 0x%x", rv);
						return;
					}
					rv = crypto_decrypt_single(cctx,
					    &in.cd, &o.cd, NULL);
				} else {
					rv = crypto_decrypt(&gd_mech, &in.cd,
					    &gd_ckey, NULL, &o.cd, NULL);
				}
				if (rv != (bad ? CRYPTO_INVALID_MAC :
				    CRYPTO_SUCCESS)) {
					KT_FAIL(ctx, "single %d fmt %d bad %d: "
					    "0x%x", single, fmt, bad, rv);
					return;
				}
				if (!gd_check(ctx, "output", out, total, off,
				    GD_PTLEN, bad ? NULL : gd_pt, GD_FILL)) {
					ktest_msg_prepend(ctx, "single %d fmt "
					    "%d bad %d: ", single, fmt, bad);
					return;
				}
				if (!bad && (o.cd.cd_offset != off ||
				    o.cd.cd_length != GD_PTLEN)) {
					KT_FAIL(ctx, "single %d fmt %d: output "
					    "descriptor %lld/%zu", single, fmt,
					    (longlong_t)o.cd.cd_offset,
					    o.cd.cd_length);
					return;
				}
			}
		}
	}
	KT_PASS(ctx);
}

/*
 * Multi-part: when the tag does not verify, final must withdraw the
 * plaintext it wrote (what earlier updates returned is the caller's).
 * In-place multi-part decryption is rejected.
 */
static void
gcm_multipart_test(ktest_ctx_hdl_t *ctx)
{
	uint8_t ct[GD_CTLEN], out[GD_PTLEN], fin[64];
	crypto_context_t cctx;
	crypto_data_t in, o, f;
	size_t got;
	int rv;

	if (gd_init() != 0) {
		KT_ERROR(ctx, "CKM_AES_GCM not available");
		return;
	}

	for (size_t cut = 0; cut <= GD_CTLEN; cut++) {
		bcopy(gd_ct, ct, GD_CTLEN);
		ct[GD_PTLEN + 2] ^= 0x80;
		if ((rv = crypto_decrypt_init(&gd_mech, &gd_ckey, NULL,
		    &cctx, NULL)) != CRYPTO_SUCCESS) {
			KT_ERROR(ctx, "init: 0x%x", rv);
			return;
		}
		mk_raw(&in, ct, cut);
		mk_raw(&o, out, sizeof (out));
		if ((rv = crypto_decrypt_update(cctx, &in, &o, NULL)) !=
		    CRYPTO_SUCCESS) {
			KT_FAIL(ctx, "cut %zu: update 1: 0x%x", cut, rv);
			crypto_cancel_ctx(cctx);
			return;
		}
		got = o.cd_length;
		mk_raw(&in, ct + cut, GD_CTLEN - cut);
		mk_raw(&o, out + got, sizeof (out) - got);
		if ((rv = crypto_decrypt_update(cctx, &in, &o, NULL)) !=
		    CRYPTO_SUCCESS) {
			KT_FAIL(ctx, "cut %zu: update 2: 0x%x", cut, rv);
			crypto_cancel_ctx(cctx);
			return;
		}
		got += o.cd_length;
		gd_fill(fin, sizeof (fin));
		mk_raw(&f, fin, sizeof (fin));
		rv = crypto_decrypt_final(cctx, &f, NULL);
		if (rv != CRYPTO_INVALID_MAC) {
			KT_FAIL(ctx, "cut %zu: final: 0x%x", cut, rv);
			return;
		}
		if (!gd_check(ctx, "final", fin, sizeof (fin), 0,
		    GD_PTLEN - got, NULL, GD_FILL)) {
			ktest_msg_prepend(ctx, "cut %zu: ", cut);
			return;
		}
	}

	if ((rv = crypto_decrypt_init(&gd_mech, &gd_ckey, NULL, &cctx,
	    NULL)) != CRYPTO_SUCCESS) {
		KT_ERROR(ctx, "init: 0x%x", rv);
		return;
	}
	bcopy(gd_ct, ct, GD_CTLEN);
	mk_raw(&in, ct, GD_CTLEN);
	rv = crypto_decrypt_update(cctx, &in, NULL, NULL);
	crypto_cancel_ctx(cctx);
	if (rv != CRYPTO_ARGUMENTS_BAD) {
		KT_FAIL(ctx, "in-place update: 0x%x, expected "
		    "CRYPTO_ARGUMENTS_BAD", rv);
		return;
	}
	KT_PASS(ctx);
}

/*
 * How much plaintext an update releases must not depend on how its input is
 * split into segments: the provider checks the output size once for the
 * whole update.  Use a 12-byte tag (a truncated 16-byte one), where the
 * held-back bytes are not a whole block, feed the ciphertext in two updates
 * split at every position, with the first update's input split in two at
 * every position, and give each call exactly the room it needs.
 */
#define	GD_TAG12	12
#define	GD_CTLEN12	(GD_PTLEN + GD_TAG12)
#define	GD_RELEASED(n)	((n) < MK_BLOCK_LEN + GD_TAG12 ? 0 : \
	((n) - GD_TAG12) & ~((size_t)MK_BLOCK_LEN - 1))

static boolean_t
gd_split_one(ktest_ctx_hdl_t *ctx, int fmt, size_t first, size_t seg)
{
	const size_t cuts[2] = { seg, 0 };
	const size_t want1 = GD_RELEASED(first);
	const size_t want2 = GD_RELEASED(GD_CTLEN12) - want1;
	uint8_t *ct = (uint8_t *)(uintptr_t)gd_ct;
	uint8_t out[GD_PTLEN];
	crypto_context_t cctx;
	crypto_data_t in, o;
	gd_obj_t obj;
	int rv;

	if ((rv = crypto_decrypt_init(&gd_mech, &gd_ckey, NULL, &cctx,
	    NULL)) != CRYPTO_SUCCESS) {
		KT_ERROR(ctx, "init: 0x%x", rv);
		return (B_FALSE);
	}
	gd_fill(out, sizeof (out));

	gd_obj(&obj, fmt, ct, first, cuts, 0, first);
	mk_raw(&o, out, want1);
	rv = crypto_decrypt_update(cctx, &obj.cd, &o, NULL);
	if (rv != CRYPTO_SUCCESS || o.cd_length != want1) {
		KT_FAIL(ctx, "fmt %d, %zu bytes split at %zu: update 1: "
		    "0x%x, %zu bytes out, expected %zu", fmt, first, seg, rv,
		    o.cd_length, want1);
		crypto_cancel_ctx(cctx);
		return (B_FALSE);
	}

	mk_raw(&in, ct + first, GD_CTLEN12 - first);
	mk_raw(&o, out + want1, want2);
	rv = crypto_decrypt_update(cctx, &in, &o, NULL);
	if (rv != CRYPTO_SUCCESS || o.cd_length != want2) {
		KT_FAIL(ctx, "fmt %d, %zu bytes split at %zu: update 2: "
		    "0x%x, %zu bytes out, expected %zu", fmt, first, seg, rv,
		    o.cd_length, want2);
		crypto_cancel_ctx(cctx);
		return (B_FALSE);
	}

	mk_raw(&o, out + want1 + want2, GD_PTLEN - want1 - want2);
	rv = crypto_decrypt_final(cctx, &o, NULL);
	if (rv != CRYPTO_SUCCESS ||
	    o.cd_length != GD_PTLEN - want1 - want2) {
		KT_FAIL(ctx, "fmt %d, %zu bytes split at %zu: final: 0x%x, "
		    "%zu bytes out", fmt, first, seg, rv, o.cd_length);
		return (B_FALSE);
	}
	return (gd_check(ctx, "plaintext", out, GD_PTLEN, 0, GD_PTLEN, gd_pt,
	    GD_FILL));
}

static void
gcm_split_test(ktest_ctx_hdl_t *ctx)
{
	if (gd_init() != 0) {
		KT_ERROR(ctx, "CKM_AES_GCM not available");
		return;
	}
	gd_params.ulTagBits = GD_TAG12 * 8;

	for (int fmt = CRYPTO_DATA_RAW; fmt <= CRYPTO_DATA_MBLK; fmt++) {
		for (size_t first = 1; first < GD_CTLEN12; first++) {
			/* seg == 0: a single segment */
			for (size_t seg = 0; seg < first; seg++) {
				if (!gd_split_one(ctx, fmt, first, seg))
					return;
				if (fmt == CRYPTO_DATA_RAW)
					break;
			}
		}
	}
	KT_PASS(ctx);
}

/* Ciphertext shorter than the tag. */
static void
gcm_short_test(ktest_ctx_hdl_t *ctx)
{
	uint8_t ct[MK_MAC_LEN], out[MK_MAC_LEN];
	crypto_context_t cctx;
	crypto_data_t in, o;
	int rv;

	if (gd_init() != 0) {
		KT_ERROR(ctx, "CKM_AES_GCM not available");
		return;
	}

	bzero(ct, sizeof (ct));
	for (size_t len = 0; len < MK_MAC_LEN; len++) {
		mk_raw(&in, ct, len);
		mk_raw(&o, out, sizeof (out));
		rv = crypto_decrypt(&gd_mech, &in, &gd_ckey, NULL, &o, NULL);
		if (rv != CRYPTO_ENCRYPTED_DATA_LEN_RANGE) {
			KT_FAIL(ctx, "crypto_decrypt, %zu bytes: 0x%x", len,
			    rv);
			return;
		}
		if ((rv = crypto_decrypt_init(&gd_mech, &gd_ckey, NULL,
		    &cctx, NULL)) != CRYPTO_SUCCESS) {
			KT_ERROR(ctx, "init: 0x%x", rv);
			return;
		}
		mk_raw(&o, out, sizeof (out));
		rv = crypto_decrypt_single(cctx, &in, &o, NULL);
		if (rv != CRYPTO_ENCRYPTED_DATA_LEN_RANGE) {
			KT_FAIL(ctx, "crypto_decrypt_single, %zu bytes: 0x%x",
			    len, rv);
			return;
		}
	}
	KT_PASS(ctx);
}

/* Single-part encryption into an output at a nonzero offset. */
static void
gcm_encrypt_offset_test(ktest_ctx_hdl_t *ctx)
{
	const size_t off = 11, total = 11 + 60 + 16 + 8;
	uint8_t out[11 + 60 + 16 + 8];
	crypto_context_t cctx;
	crypto_data_t in;
	gd_obj_t o;
	int rv;

	if (gd_init() != 0) {
		KT_ERROR(ctx, "CKM_AES_GCM not available");
		return;
	}

	for (int fmt = CRYPTO_DATA_RAW; fmt <= CRYPTO_DATA_MBLK; fmt++) {
		gd_fill(out, total);
		mk_raw(&in, (void *)gd_pt, GD_PTLEN);
		gd_obj(&o, fmt, out, total, gd_cuts[fmt == CRYPTO_DATA_RAW ?
		    0 : 3], off, total - off);
		if ((rv = crypto_encrypt_init(&gd_mech, &gd_ckey, NULL, &cctx,
		    NULL)) != CRYPTO_SUCCESS) {
			KT_ERROR(ctx, "init: 0x%x", rv);
			return;
		}
		rv = crypto_encrypt_single(cctx, &in, &o.cd, NULL);
		if (rv != CRYPTO_SUCCESS) {
			KT_FAIL(ctx, "fmt %d: crypto_encrypt_single: 0x%x",
			    fmt, rv);
			return;
		}
		if (!gd_check(ctx, "ciphertext", out, total, off, GD_CTLEN,
		    gd_ct, GD_FILL)) {
			ktest_msg_prepend(ctx, "fmt %d: ", fmt);
			return;
		}
		if (o.cd.cd_offset != off || o.cd.cd_length != GD_CTLEN) {
			KT_FAIL(ctx, "fmt %d: output descriptor %lld/%zu", fmt,
			    (longlong_t)o.cd.cd_offset, o.cd.cd_length);
			return;
		}
	}
	KT_PASS(ctx);
}

int
aes_modes_ktest_register(ktest_module_hdl_t *km)
{
	ktest_suite_hdl_t *ks;
	int ret;

	if ((ret = ktest_add_suite(km, "mac_layout", &ks)) != 0 ||
	    (ret = ktest_add_test(ks, "cmac_rfc4493_test", cmac_rfc4493_test,
	    KTEST_FLAG_NONE)) != 0 ||
	    (ret = ktest_add_test(ks, "cmac_layout_test", cmac_layout_test,
	    KTEST_FLAG_NONE)) != 0 ||
	    (ret = ktest_add_test(ks, "gmac_layout_test", gmac_layout_test,
	    KTEST_FLAG_NONE)) != 0)
		return (ret);

	if ((ret = ktest_add_suite(km, "output_segments", &ks)) != 0 ||
	    (ret = ktest_add_test(ks, "uio_continuation_test",
	    uio_continuation_test, KTEST_FLAG_NONE)) != 0 ||
	    (ret = ktest_add_test(ks, "contig_helper_test",
	    contig_helper_test, KTEST_FLAG_NONE)) != 0)
		return (ret);

	if ((ret = ktest_add_suite(km, "gcm_decrypt", &ks)) != 0 ||
	    (ret = ktest_add_test(ks, "gcm_inplace_test", gcm_inplace_test,
	    KTEST_FLAG_NONE)) != 0 ||
	    (ret = ktest_add_test(ks, "gcm_wipe_test", gcm_wipe_test,
	    KTEST_FLAG_NONE)) != 0 ||
	    (ret = ktest_add_test(ks, "gcm_multipart_test",
	    gcm_multipart_test, KTEST_FLAG_NONE)) != 0 ||
	    (ret = ktest_add_test(ks, "gcm_split_test", gcm_split_test,
	    KTEST_FLAG_NONE)) != 0 ||
	    (ret = ktest_add_test(ks, "gcm_short_test", gcm_short_test,
	    KTEST_FLAG_NONE)) != 0 ||
	    (ret = ktest_add_test(ks, "gcm_encrypt_offset_test",
	    gcm_encrypt_offset_test, KTEST_FLAG_NONE)) != 0)
		return (ret);

	if ((ret = ktest_add_suite(km, "ctr_output", &ks)) != 0 ||
	    (ret = ktest_add_test(ks, "ctr_output_test", ctr_output_test,
	    KTEST_FLAG_NONE)) != 0)
		return (ret);

	return (0);
}
