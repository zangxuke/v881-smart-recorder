/**
 * @file aec.cpp  WebRTC Acoustic Echo Cancellation (AEC)
 *
 * Copyright (C) 2010 Alfred E. Heggestad
 *
 * [cx] Patched by scripts/aec_patch/:
 *      1. level_estimation / voice_detection turned on so GetStatistics()
 *         actually reports output_rms_dbfs / voice_detected
 *      2. stream delay taken from env CX_AEC_DELAY instead of hardcoded 20 ms
 *      3. one line per second of real AEC3 metrics (ERLE, delay estimate,
 *         residual echo likelihood, filter divergence) when CX_AEC_STAT != 0
 *      Original upstream file kept as aec.cpp.orig
 */

#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>

#include <re.h>
#include <rem.h>
#include <baresip.h>
#include "aec.h"


/**
 * @defgroup webrtc_aec webrtc_aec
 *
 * Acoustic Echo Cancellation (AEC) using WebRTC SDK.
 *
 * Configuration options:
 *
 \verbatim
  webrtc_aec_extended_filter {yes,no} # Enable extended_filter
 \endverbatim
 *
 * This code is experimental.
 *
 * Reference:
 *
 *     https://webrtc.org/native-code/
 */


using namespace webrtc;

static bool webrtc_aec_extended_filter;

static void aec_destructor(void *arg)
{
	struct aec *st = (struct aec *)arg;

	if (st->inst)
		delete st->inst;

	/* [cx] the ring is allocated with mem_alloc, not part of the struct */
	if (st->fifo)
		mem_deref(st->fifo);
	if (st->rblock)
		mem_deref(st->rblock);

	/* [cx] finish the dump: flush whatever is buffered, then close */
	if (st->dump_fd >= 0) {
		if (st->dump_buf && st->dump_n)
			(void)write(st->dump_fd, st->dump_buf,
				    st->dump_n * 2 * sizeof(int16_t));
		(void)close(st->dump_fd);
		st->dump_fd = -1;
	}
	if (st->dump_buf)
		mem_deref(st->dump_buf);

	mtx_destroy(&st->mutex);
}


/* [cx] ---- optional<> helpers ------------------------------------------- */

/* [cx] monotonic clock, so `wall` in the stat line is real elapsed time and
 * not "how long we think a second should be". */
static int64_t cx_now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}


static const char *fmt_d(char *buf, size_t n, const absl::optional<double> &v)
{
	if (v.has_value())
		(void)snprintf(buf, n, "%.1f", *v);
	else
		(void)snprintf(buf, n, "-");
	return buf;
}


static const char *fmt_i(char *buf, size_t n, const absl::optional<int32_t> &v)
{
	if (v.has_value())
		(void)snprintf(buf, n, "%d", (int)*v);
	else
		(void)snprintf(buf, n, "-");
	return buf;
}


static const char *fmt_b(char *buf, size_t n, const absl::optional<bool> &v)
{
	if (v.has_value())
		(void)snprintf(buf, n, "%d", *v ? 1 : 0);
	else
		(void)snprintf(buf, n, "-");
	return buf;
}


/*
 * [cx] One line of AEC3 internals, printed once per second from the capture
 * thread.  `att` is measured by us around ProcessStream(): it is the actual
 * attenuation applied to the microphone signal, in dB.  If `att` is near 0
 * the canceller is not subtracting anything, whatever the other numbers say.
 *
 *   erle  echo return loss enhancement reported by AEC3 (dB)
 *   erl   echo return loss, how much quieter the echo is than the far end
 *   dly   delay median / std-dev estimated by AEC3 (ms)
 *   res   residual echo likelihood 0..1
 *   div   fraction of time the adaptive filter was divergent
 *   vad   voice activity detected on the near end
 */
void webrtc_aec_dump_stats(struct aec *aec)
{
	char b_erle[16], b_erl[16], b_dmed[16], b_dsd[16], b_inst[16];
	char b_res[16], b_div[16], b_vad[16], b_att[16];
	char in_dbfs[16], out_dbfs[16], ref_dbfs[16];
	char b_ratio[16], b_wall[16];
	char line[400];
	int64_t now_ns;
	uint32_t wall_ms;
	double ratio;
	AudioProcessingStats s;

	if (!aec || !aec->inst)
		return;

	s = aec->inst->GetStatistics();

	/* [cx] wall clock between two dumps.  Without it "dec=52" is ambiguous:
	 * 52 blocks could mean the far end starved, or that this window simply
	 * was not a second long. */
	now_ns = cx_now_ns();
	wall_ms = aec->last_ns
		? (uint32_t)((now_ns - aec->last_ns) / 1000000)
		: 0;
	aec->last_ns = now_ns;
	(void)snprintf(b_wall, sizeof(b_wall), "%u", wall_ms);

	/* [cx] long-run sample ratio of the two clocks.  Should sit at 1.000
	 * for a healthy call; below 1 means the far end is starving, above 1
	 * means it is piling up. */
	ratio = aec->enc_smp ? (double)aec->dec_smp / (double)aec->enc_smp : 0.0;
	(void)snprintf(b_ratio, sizeof(b_ratio), "%.3f", ratio);

	if (aec->in_sq > 1e-20) {
		size_t nsmp = (size_t)aec->stat_blk * aec->blocksize;
		double in_db  = 10.0 * log10(aec->in_sq  / (double)nsmp + 1e-20);
		double out_db = 10.0 * log10(aec->out_sq / (double)nsmp + 1e-20);
		(void)snprintf(in_dbfs,  sizeof(in_dbfs),  "%.1f", in_db);
		(void)snprintf(out_dbfs, sizeof(out_dbfs), "%.1f", out_db);
		(void)snprintf(b_att, sizeof(b_att), "%.1f", in_db - out_db);
	}
	else {
		(void)snprintf(in_dbfs,  sizeof(in_dbfs),  "-");
		(void)snprintf(out_dbfs, sizeof(out_dbfs), "-");
		(void)snprintf(b_att, sizeof(b_att), "-");
	}

	/* [cx] far-end reference level.  ref loud + in silent == the speaker
	 * never played it (or was muted); ref silent == the far end sent
	 * nothing.  Without this the two look identical in the log. */
	if (aec->ref_sq > 1e-20 && aec->stat_blk) {
		double ref_db = 10.0 * log10(aec->ref_sq /
					    ((double)aec->stat_blk *
					     (double)aec->blocksize) + 1e-20);
		(void)snprintf(ref_dbfs, sizeof(ref_dbfs), "%.1f", ref_db);
	}
	else {
		(void)snprintf(ref_dbfs, sizeof(ref_dbfs), "-");
	}

	/* build the whole line with libc snprintf and hand it over as %s --
	 * re's own printf has a %f but we do not want to depend on its
	 * precision handling for a line we look at every second. */
	(void)snprintf(line, sizeof(line),
		       "webrtc_aec: STAT delay=%ums fifo=%d wall=%sms"
		       " d/e=%s ur=%u drop=%llu rs=%u(o%u,s%u) dmax=%ums"
		       " | erle=%s erl=%s dly=%s/%s(now %s) res=%s div=%s vad=%s"
		       " ref=%s in=%s out=%s att=%s",
		       aec->delay_ms,
		       aec->fifo_on,
		       b_wall,
		       b_ratio,
		       aec->fifo_underrun,
		       (unsigned long long)aec->fifo_drop,
		       aec->fifo_rsync, aec->rsync_ovf, aec->rsync_stall,
		       (unsigned)(aec->dec_max * 1000 / (aec->srate ? aec->srate : 1)),
		       fmt_d(b_erle, sizeof(b_erle),
			     s.echo_return_loss_enhancement),
		       fmt_d(b_erl, sizeof(b_erl), s.echo_return_loss),
		       fmt_i(b_dmed, sizeof(b_dmed), s.delay_median_ms),
		       fmt_i(b_dsd, sizeof(b_dsd),
			     s.delay_standard_deviation_ms),
		       fmt_i(b_inst, sizeof(b_inst), s.delay_ms),
		       fmt_d(b_res, sizeof(b_res), s.residual_echo_likelihood),
		       fmt_d(b_div, sizeof(b_div),
			     s.divergent_filter_fraction),
		       fmt_b(b_vad, sizeof(b_vad), s.voice_detected),
		       ref_dbfs, in_dbfs, out_dbfs, b_att);

	info("%s\n", line);
}


/* [cx] ---- capture-clocked render ring ---------------------------------- */

/* [cx] Drop the oldest samples until only fifo_tgt are left, i.e. keep the
 * newest audio (that is the part the speaker is about to play) and throw the
 * stale head away.  Called on overflow and when re-priming after a stall, so
 * the alignment error never exceeds one target level instead of accumulating.
 */
static void fifo_flush_to_tgt(struct aec *aec)
{
	size_t excess, i;

	if (aec->fifo_fill <= aec->fifo_tgt)
		return;

	excess = aec->fifo_fill - aec->fifo_tgt;

	for (i = 0; i < excess; i++) {
		aec->fifo_rd++;
		if (aec->fifo_rd >= aec->fifo_cap)
			aec->fifo_rd = 0;
	}

	aec->fifo_fill = aec->fifo_tgt;
	aec->fifo_drop += excess;
}


void webrtc_aec_fifo_write(struct aec *aec, const float *sampv, size_t sampc)
{
	size_t i;

	if (!aec || !aec->fifo_on || !aec->fifo)
		return;

	if (sampc > aec->dec_max)
		aec->dec_max = sampc;

	for (i = 0; i < sampc; i++) {
		aec->fifo[aec->fifo_wr] = sampv[i];
		aec->fifo_wr++;
		if (aec->fifo_wr >= aec->fifo_cap)
			aec->fifo_wr = 0;

		if (aec->fifo_fill < aec->fifo_cap) {
			aec->fifo_fill++;
		}
		else {
			/* Overflow: the far end handed us more than we could hold
			 * (a network stall followed by one big burst does this).
			 * Dropping a sample at a time is what killed us before --
			 * the reference slid away from the playback and AEC3 could
			 * never catch up.  Flush back to the target level instead,
			 * which bounds the damage to one target's worth. */
			aec->fifo_rsync++;
			aec->rsync_ovf++;
			info("webrtc_aec: resync: render ring overflow at cap"
			     " (%ums), flushed to target %ums\n",
			     (unsigned)aec->fifo_cap_ms,
			     (unsigned)(aec->fifo_tgt * 1000 / aec->srate));
			fifo_flush_to_tgt(aec);
		}
	}

	aec->dec_smp += sampc;
	aec->dec_blk += (uint32_t)(sampc / aec->blocksize);

	if (!aec->fifo_started && aec->fifo_fill >= aec->fifo_tgt) {
		/* Prime (or re-prime after a stall) to exactly the target level
		 * so the very first block handed to AEC3 is already aligned. */
		fifo_flush_to_tgt(aec);
		aec->fifo_started = 1;
		aec->fifo_stall = 0;
	}
}


const float *webrtc_aec_fifo_read(struct aec *aec)
{
	size_t k;

	if (!aec || !aec->fifo || !aec->rblock)
		return NULL;

	/* Hold everything until the ring reached its target level once: feeding
	 * the canceller a half-empty buffer at call setup makes the first
	 * seconds pure garbage. */
	if (!aec->fifo_started) {
		memset(aec->rblock, 0, aec->blocksize * sizeof(float));
		return aec->rblock;
	}

	if (aec->fifo_fill >= aec->blocksize) {
		for (k = 0; k < aec->blocksize; k++) {
			aec->rblock[k] = aec->fifo[aec->fifo_rd];
			aec->fifo_rd++;
			if (aec->fifo_rd >= aec->fifo_cap)
				aec->fifo_rd = 0;
			aec->fifo_fill--;
		}
		aec->fifo_stall = 0;
	}
	else {
		/* Starved: hand over silence and count it. */
		memset(aec->rblock, 0, aec->blocksize * sizeof(float));
		aec->fifo_underrun++;

		/* A short gap is normal packet loss and AEC3 rides over it.  A
		 * long one means the far end really stopped; when it comes back
		 * it will deliver everything at once, and feeding that stale
		 * audio for the next second and a half is worse than starting
		 * over.  Flag a resync so the next write re-primes. */
		if (aec->fifo_stall >= (AEC_FIFO_STALL_MS / BLOCKSIZE)) {
			aec->fifo_rsync++;
			aec->rsync_stall++;
			aec->fifo_started = 0;
			aec->fifo_stall    = 0;
			aec->fifo_rd       = aec->fifo_wr;
			aec->fifo_fill     = 0;
			info("webrtc_aec: resync: far end starved > %ums,"
			     " re-priming ring\n", AEC_FIFO_STALL_MS);
		}
		else {
			aec->fifo_stall++;
		}
	}

	return aec->rblock;
}


/* [cx] ---- ground-truth recorder ---------------------------------------- */

/* One 10 ms pair per call: render block (what we hand to AEC3 as the far end)
 * and capture block (what the microphone hears).  Written as interleaved
 * s16 stereo; offline cross-correlation of the two gives the real delay and,
 * more importantly, whether it stays put for the whole call. */
void webrtc_aec_dump_block(struct aec *aec, const float *ref,
			   const float *cap, size_t sampc)
{
	size_t i;

	if (!aec || aec->dump_fd < 0 || !aec->dump_buf || !cap)
		return;

	if (aec->dump_blk >= aec->dump_limit) {
		if (aec->dump_n) {
			(void)write(aec->dump_fd, aec->dump_buf,
				    aec->dump_n * 2 * sizeof(int16_t));
			aec->dump_n = 0;
		}
		(void)close(aec->dump_fd);
		aec->dump_fd = -1;
		info("webrtc_aec: dump finished (%u blocks, %ums)\n",
		     aec->dump_blk, aec->dump_blk * BLOCKSIZE);
		return;
	}

	for (i = 0; i < sampc; i++) {
		float r = ref ? ref[i] : 0.0f;
		float c = cap[i];

		if (r >  1.0f) r =  1.0f;
		if (r < -1.0f) r = -1.0f;
		if (c >  1.0f) c =  1.0f;
		if (c < -1.0f) c = -1.0f;

		aec->dump_buf[2 * aec->dump_n + 0] = (int16_t)(r * 32767.0f);
		aec->dump_buf[2 * aec->dump_n + 1] = (int16_t)(c * 32767.0f);
		aec->dump_n++;

		/* flush once a second: writing every 10 ms would put the SD
		 * write on the audio path for no reason */
		if (aec->dump_n >= aec->dump_cap) {
			(void)write(aec->dump_fd, aec->dump_buf,
				    aec->dump_n * 2 * sizeof(int16_t));
			aec->dump_n = 0;
		}
	}

	aec->dump_blk++;
}


int webrtc_aec_alloc(struct aec **stp, void **ctx, struct aufilt_prm *prm)
{
	struct aec *aec;
	int err = 0;
	Config config;
	AudioProcessing::Config processing;

	if (!stp || !ctx || !prm)
		return EINVAL;

	if (prm->ch > MAX_CHANNELS) {
		warning("webrtc_aec: unsupported channels (%u > %u)\n",
			prm->ch, MAX_CHANNELS);
		return ENOTSUP;
	}

	if (*ctx) {
		aec = (struct aec *)*ctx;

		if (prm->srate != aec->srate) {

			warning("webrtc_aec: srate mismatch\n");
			return ENOTSUP;
		}

		*stp = (struct aec *)mem_ref(*ctx);
		return 0;
	}

	aec = (struct aec *)mem_zalloc(sizeof(*aec), aec_destructor);
	if (!aec)
		return ENOMEM;

	aec->srate = prm->srate;
	aec->ch    = prm->ch;

	/* [cx] mem_zalloc() zeroes the struct, and fd 0 is stdin -- make sure a
	 * missing dump cannot end up writing PCM into the console. */
	aec->dump_fd = -1;

	err = mtx_init(&aec->mutex, mtx_plain) != thrd_success;
	if (err) {
		err = ENOMEM;
		goto out;
	}

	// NOTE: excluding channel count
	aec->blocksize  = prm->srate * BLOCKSIZE / 1000;

	/* [cx] runtime tunables -- no recompile needed to try a new delay */
	{
		const char *e;
		int d = AEC_DELAY_DEFAULT;

		e = getenv("CX_AEC_DELAY");
		if (e && *e) {
			d = atoi(e);
			if (d < 0)   d = 0;
			if (d > 500) d = 500;
		}
		aec->delay_ms = d;

		e = getenv("CX_AEC_STAT");
		aec->stat_on = (e && *e && e[0] == '0') ? 0 : 1;

		e = getenv("CX_AEC_FIFO");
		aec->fifo_on = (e && *e && e[0] == '0') ? 0 : 1;
	}

	/* [cx] allocate the capture-clocked render ring */
	if (aec->fifo_on) {
		const char *e = getenv("CX_AEC_FIFO_MS");
		const char *c = getenv("CX_AEC_CAP_MS");
		int tgt_ms = AEC_FIFO_TGT_MS;
		int cap_ms = AEC_FIFO_CAP_MS;

		if (e && *e) {
			tgt_ms = atoi(e);
			if (tgt_ms < BLOCKSIZE) tgt_ms = BLOCKSIZE;
			if (tgt_ms > 400)       tgt_ms = 400;
		}

		/* [cx] ring capacity is the one knob that changed the result
		 * from "30 s clean" to "echo within 20 s", so make it a runtime
		 * parameter and clamp it into a sane range. */
		if (c && *c) {
			cap_ms = atoi(c);
			if (cap_ms < tgt_ms + 40) cap_ms = tgt_ms + 40;
			if (cap_ms > AEC_FIFO_MAX_MS) cap_ms = AEC_FIFO_MAX_MS;
		}

		aec->fifo_cap_ms = (uint32_t)cap_ms;
		aec->fifo_cap = (size_t)prm->srate * (size_t)cap_ms / 1000;
		aec->fifo_tgt = (size_t)prm->srate * (size_t)tgt_ms / 1000;
		aec->fifo     = (float *)mem_alloc(aec->fifo_cap * sizeof(float),
						   NULL);
		aec->rblock   = (float *)mem_alloc(aec->blocksize * sizeof(float),
						   NULL);
		if (!aec->fifo || !aec->rblock) {
			err = ENOMEM;
			goto out;
		}
		memset(aec->fifo, 0, aec->fifo_cap * sizeof(float));

		/* [cx] optional pair recorder, see webrtc_aec_dump_block() */
		{
			const char *p = getenv("CX_AEC_DUMP");

			if (p && *p && aec->rblock) {
				const char *e = getenv("CX_AEC_DUMP_MS");
				int ms = (e && *e) ? atoi(e) : 30000;

				if (ms < 2000)   ms = 2000;
				if (ms > 120000) ms = 120000;

				aec->dump_limit = (uint32_t)(ms / BLOCKSIZE);
				aec->dump_cap   = (size_t)prm->srate;
				aec->dump_buf   = (int16_t *)mem_alloc(
					aec->dump_cap * 2 * sizeof(int16_t), NULL);
				if (!aec->dump_buf) {
					err = ENOMEM;
					goto out;
				}

				/* [cx] O_APPEND, not O_TRUNC: every call
				 * re-creates the shared state, and truncating
				 * here wiped 60 s of recording when the phone
				 * app crashed and redialled.  Consecutive
				 * calls simply concatenate; delete the file
				 * before a measurement run instead. */
				aec->dump_fd = open(p, O_WRONLY | O_CREAT |
						    O_APPEND, 0644);
				if (aec->dump_fd < 0)
					warning("webrtc_aec: cannot open %s: %s\n",
						p, strerror(errno));
				else
					info("webrtc_aec: dumping"
					     " (render,capture) pairs to %s"
					     " for %dms\n", p, ms);
			}
		}
	}

	info("webrtc_aec: creating shared state:"
	     " [%u Hz, %u channels, blocksize %u samples]"
	     " delay=%dms fifo=%d tgt=%ums cap=%ums\n",
	     prm->srate, prm->ch, aec->blocksize,
	     aec->delay_ms, aec->fifo_on,
	     aec->fifo_on
		     ? (unsigned)((size_t)aec->fifo_tgt * 1000 / prm->srate)
		     : 0u,
	     aec->fifo_on ? (unsigned)aec->fifo_cap_ms : 0u);

	aec->inst = AudioProcessingBuilder().Create();
	if (!aec->inst) {
		err = ENODEV;
		goto out;
	}

	processing.echo_canceller.enabled = true;
	processing.echo_canceller.mobile_mode = false;
	processing.gain_controller1.enabled = true;
	processing.gain_controller1.mode =
		AudioProcessing::Config::GainController1::kAdaptiveDigital;

	/* [cx] these two only enable reporting in GetStatistics(), they do not
	 * change the signal.  Without them output_rms_dbfs / voice_detected
	 * stay empty and we cannot tell "no echo" from "not running". */
	processing.level_estimation.enabled = true;
	processing.voice_detection.enabled = true;

	aec->inst->ApplyConfig(processing);

	/* [cx] read the config back: ApplyConfig returns void in 1.3, so this
	 * is the only way to prove the AEC really got enabled. */
	{
		AudioProcessing::Config got = aec->inst->GetConfig();
		info("webrtc_aec: config check: aec=%d mobile=%d agc1=%d(mode %d)"
		     " ns=%d lvl=%d vad=%d\n",
		     got.echo_canceller.enabled ? 1 : 0,
		     got.echo_canceller.mobile_mode ? 1 : 0,
		     got.gain_controller1.enabled ? 1 : 0,
		     (int)got.gain_controller1.mode,
		     got.noise_suppression.enabled ? 1 : 0,
		     got.level_estimation.enabled ? 1 : 0,
		     got.voice_detection.enabled ? 1 : 0);
	}

 out:
	if (err)
		mem_deref(aec);
	else {
		*stp = aec;
		*ctx = aec;
	}

	return err;
}


static struct aufilt webrtc_aec = {
	.name    = "webrtc_aec",
	.encupdh = webrtc_aec_encode_update,
	.ench    = webrtc_aec_encode,
	.decupdh = webrtc_aec_decode_update,
	.dech    = webrtc_aec_decode
};


static int module_init(void)
{
	aufilt_register(baresip_aufiltl(), &webrtc_aec);

	struct conf *conf = conf_cur();
	conf_get_bool(
		conf,
		"webrtc_aec_extended_filter",
		&webrtc_aec_extended_filter
	);

	return 0;
}


static int module_close(void)
{
	aufilt_unregister(&webrtc_aec);
	return 0;
}


extern "C" const struct mod_export DECL_EXPORTS(webrtc_aec) = {
	"webrtc_aec",
	"aufilt",
	module_init,
	module_close
};
