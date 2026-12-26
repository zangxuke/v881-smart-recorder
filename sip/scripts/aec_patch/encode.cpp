/**
 * @file encode.cpp  WebRTC Acoustic Echo Cancellation (AEC) -- Encode
 *
 * Copyright (C) 2010 Alfred E. Heggestad
 *
 * [cx] Patched by scripts/aec_patch/:
 *      - stream delay now comes from struct aec (env CX_AEC_DELAY) instead of
 *        the hardcoded SOUND_CARD_BUF 20 ms
 *      - measures real attenuation around ProcessStream() and prints one line
 *        of AEC3 metrics per second
 *      Original upstream file kept as encode.cpp.orig
 */

#include <string.h>
#include <re.h>
#include <rem.h>
#include <baresip.h>
#include "aec.h"


struct aec_enc {
	struct aufilt_enc_st af;  /* inheritance */

	struct aec *aec;
};


static void enc_destructor(void *arg)
{
	struct aec_enc *st = (struct aec_enc *)arg;

	list_unlink(&st->af.le);
	mem_deref(st->aec);
}


int webrtc_aec_encode_update(struct aufilt_enc_st **stp, void **ctx,
			     const struct aufilt *af, struct aufilt_prm *prm,
			     const struct audio *au)
{
	struct aec_enc *st;
	int err;

	if (!stp || !af || !prm)
		return EINVAL;

	switch (prm->fmt) {

	case AUFMT_S16LE:
	case AUFMT_FLOAT:
		break;

	default:
		warning("webrtc_aec: enc: unsupported sample format (%s)\n",
			aufmt_name((enum aufmt)prm->fmt));
		return ENOTSUP;
	}

	if (*stp)
		return 0;

	st = (struct aec_enc *)mem_zalloc(sizeof(*st), enc_destructor);
	if (!st)
		return ENOMEM;

	err = webrtc_aec_alloc(&st->aec, ctx, prm);
	if (err)
		goto out;

 out:
	if (err)
		mem_deref(st);
	else
		*stp = (struct aufilt_enc_st *)st;

	return err;
}


static int encode_float(struct aec_enc *enc, float *sampv, size_t sampc)
{
	struct aec *aec = enc->aec;
	StreamConfig config(aec->srate, aec->ch);
	size_t i, k;
	int r;
	int err = 0;

	if (sampc % aec->blocksize)
		return EINVAL;

	mtx_lock(&aec->mutex);

	for (i = 0; i < sampc; i += aec->blocksize) {

		const float *src = &sampv[i];
		float *dest = &sampv[i];
		double e_in = 0.0;
		double e_ref = 0.0;

		/* [cx] In fifo mode the far end is pushed here, on the capture
		 * clock, one block per capture block.  decode.cpp then only
		 * fills the ring.  This is what keeps
		 * render_call_counter_ - capture_call_counter_ constant, which
		 * is the only thing AEC3's delay estimator really needs. */
		if (aec->fifo_on) {
			const float *rsrc = webrtc_aec_fifo_read(aec);
			float *rdst = aec->rblock;

			if (rsrc) {
				webrtc_aec_dump_block(aec, rsrc, src,
						      aec->blocksize);

				/* [cx] level of the reference AEC3 actually
				 * sees.  Without it "in=-57 dBFS" is
				 * unreadable: it could mean the far end sent
				 * silence, or that the speaker never played
				 * it.  With ref on the same line the two are
				 * trivially distinguishable. */
				if (aec->stat_on) {
					for (k = 0; k < aec->blocksize; k++)
						e_ref += (double)rsrc[k] *
							 (double)rsrc[k];
				}

				(void)aec->inst->ProcessReverseStream(
					&rsrc, config, config, &rdst);
			}
		}

		if (aec->stat_on) {
			for (k = 0; k < aec->blocksize; k++)
				e_in += (double)src[k] * (double)src[k];
		}

		// NOTE: important
		aec->inst->set_stream_delay_ms(aec->delay_ms);

		r = aec->inst->ProcessStream(&src, config,
					     config, &dest);
		if (r != 0) {
			warning("webrtc_aec: encode:"
				" ProcessStream error (%d)\n",
				r);
			err = EPROTO;
			goto out;
		}

		if (aec->stat_on) {
			double e_out = 0.0;

			for (k = 0; k < aec->blocksize; k++)
				e_out += (double)dest[k] * (double)dest[k];

			aec->in_sq  += e_in;
			aec->out_sq += e_out;
			aec->ref_sq += e_ref;

			if (++aec->stat_blk >= AEC_STAT_BLOCKS) {
				webrtc_aec_dump_stats(aec);
				aec->stat_blk = 0;
				aec->in_sq    = 0.0;
				aec->out_sq   = 0.0;
				aec->ref_sq   = 0.0;
			}
		}
	}

	/* [cx] totals for the far/near clock ratio in the stat line */
	aec->enc_smp += sampc;
	aec->enc_blk += (uint32_t)(sampc / aec->blocksize);

 out:
	mtx_unlock(&aec->mutex);

	return err;
}


int webrtc_aec_encode(struct aufilt_enc_st *st, struct auframe *af)
{
	struct aec_enc *enc = (struct aec_enc *)st;
	float *flt;
	int err = 0;

	if (!st || !af)
		return EINVAL;

	switch (af->fmt) {

	case AUFMT_S16LE:
		/* convert from S16 to FLOAT */
		flt = (float *)mem_alloc(af->sampc * sizeof(float), NULL);
		if (!flt)
			return ENOMEM;

		auconv_from_s16(AUFMT_FLOAT, flt,
				(int16_t *)af->sampv, af->sampc);

		/* process */
		err = encode_float(enc, flt, af->sampc);

		/* convert from FLOAT to S16 */
		auconv_to_s16((int16_t *)af->sampv, AUFMT_FLOAT,
			      flt, af->sampc);

		mem_deref(flt);
		break;

	case AUFMT_FLOAT:
		err = encode_float(enc, (float *)af->sampv, af->sampc);
		break;

	default:
		return ENOTSUP;
	}

	return err;
}
