/**
 * @file aec.h  WebRTC Acoustic Echo Cancellation (AEC) -- internal API
 *
 * Copyright (C) 2010 Alfred E. Heggestad
 *
 * [cx] Patched by scripts/aec_patch/ -- adds runtime diagnostics and a
 *      capture-clocked render buffer.
 *      Original upstream file is kept next to this one as aec.h.orig
 */

#define WEBRTC_POSIX 1
#include <stdint.h>
#include <modules/audio_processing/include/audio_processing.h>
#include <modules/audio_processing/include/audio_processing_statistics.h>


#define MAX_CHANNELS         1
#define BLOCKSIZE           10  /* ms */

/* [cx] defaults, overridable by environment variables (see aec.cpp) */
#define AEC_DELAY_DEFAULT   20   /* ms, value handed to set_stream_delay_ms */
#define AEC_STAT_BLOCKS    100   /* 100 blocks * 10 ms = 1 s per stat line */

/* Ring capacity must absorb far-end bursts, but it must NOT grow so large
 * that stale render can pile up: AEC3 only searches ~500 ms of delay, so a
 * ring that silently accumulates 2 s of un-played far-end audio puts the
 * reference beyond reach and the canceller stops working altogether (measured
 * on the board: cap=2000 -> dly stuck at 208 ms, erle 0.2, echo within 20 s).
 * cap=500 kept the reference inside the search window and gave ~30 s of clean
 * audio, so 500 is the default and the ceiling is 1000 for experiments.
 * Runtime override: CX_AEC_CAP_MS (100..AEC_FIFO_MAX_MS). */
#define AEC_FIFO_MAX_MS   1000   /* ring capacity ceiling           */
#define AEC_FIFO_CAP_MS    500   /* default ring capacity           */
#define AEC_FIFO_TGT_MS     60   /* target water level, i.e. added delay */
#define AEC_FIFO_STALL_MS  500   /* starved longer than this -> resync  */

using namespace webrtc;


struct aec {
	AudioProcessing *inst;
	mtx_t mutex;
	uint32_t srate;
	uint8_t ch;
	uint32_t blocksize;

	/* [cx] runtime diagnostics -- no effect on signal path when stat_on==0 */
	int      delay_ms;      /* CX_AEC_DELAY */
	int      stat_on;       /* CX_AEC_STAT (default on) */
	uint32_t stat_blk;      /* blocks accumulated in current window */
	double   in_sq;         /* sum of squares, AEC input  */
	double   out_sq;        /* sum of squares, AEC output */
	double   ref_sq;        /* sum of squares, far-end reference (render) */
	uint32_t dec_blk;       /* blocks seen on the reverse (render) path */

	/* [cx] counter/sample totals, used to compare the two clocks */
	uint32_t enc_blk;
	uint64_t enc_smp;
	uint64_t dec_smp;
	int64_t  last_ns;

	/*
	 * [cx] capture-clocked render buffer.
	 *
	 * baresip runs aufilt decode from the RTP receive path and aufilt encode
	 * from the sound-card capture path.  Those are two independent clocks, so
	 * the number of ProcessReverseStream() calls per second follows network
	 * jitter while ProcessStream() follows alsa.  AEC3 aligns the two streams
	 * by call counter (render_call_counter_ - capture_call_counter_), so any
	 * mismatch shows up as a wandering delay estimate and the matched filter
	 * never converges.
	 *
	 * With fifo_on we do not feed ProcessReverseStream() from decode at all.
	 * decode only pushes far-end samples into a ring, and encode pulls exactly
	 * one block per capture block.  The two streams then advance 1:1 and the
	 * only difference is a constant, well-defined buffer delay.
	 */
	int      fifo_on;       /* CX_AEC_FIFO (default on) */
	float   *fifo;          /* ring, fifo_cap samples          */
	float   *rblock;        /* scratch block for ProcessReverseStream */
	size_t   fifo_cap;      /* capacity in samples             */
	uint32_t fifo_cap_ms;   /* capacity in ms, for the stat line */
	size_t   fifo_rd;
	size_t   fifo_wr;
	size_t   fifo_fill;
	size_t   fifo_tgt;      /* target fill, samples            */
	int      fifo_started;  /* set once the ring reached fifo_tgt */
	uint32_t fifo_underrun; /* blocks that had to be zero-filled   */
	uint64_t fifo_drop;     /* samples dropped because the ring was full */

	/* [cx] discontinuity handling.  Losing or inventing far-end samples puts
	 * the reference out of step with what the speaker is playing, and AEC3
	 * can never win that back on its own.  Instead of dribbling the error
	 * away sample by sample we detect the event, flush, and re-prime to the
	 * target level, so the alignment error stays bounded by fifo_tgt. */
	uint32_t fifo_rsync;    /* resync events, overflow or stall    */
	uint32_t fifo_stall;    /* consecutive starved blocks          */
	uint32_t rsync_ovf;     /* resync caused by overflow           */
	uint32_t rsync_stall;   /* resync caused by a long stall       */
	size_t   dec_max;       /* largest single decode chunk, samples */

	/* [cx] ground-truth recorder.  CX_AEC_DUMP=<path> writes interleaved
	 * s16 pairs (render block, capture block), 80 + 80 samples per 10 ms.
	 * Offline cross-correlation of the two channels then tells us the real
	 * delay and whether it is stable, which is the one thing the AEC3
	 * statistics cannot tell us when the canceller goes quiet. */
	int      dump_fd;
	int16_t *dump_buf;
	size_t   dump_n;        /* samples per channel already buffered */
	size_t   dump_cap;      /* samples per channel, one flush worth */
	uint32_t dump_blk;      /* blocks written so far                */
	uint32_t dump_limit;    /* stop after this many blocks          */
};


/* Encoder */

int webrtc_aec_encode_update(struct aufilt_enc_st **stp, void **ctx,
			     const struct aufilt *af, struct aufilt_prm *prm,
			     const struct audio *au);
int webrtc_aec_encode(struct aufilt_enc_st *st, struct auframe *af);


/* Decoder */

int webrtc_aec_decode_update(struct aufilt_dec_st **stp, void **ctx,
			     const struct aufilt *af, struct aufilt_prm *prm,
			     const struct audio *au);
int webrtc_aec_decode(struct aufilt_dec_st *st, struct auframe *af);


/* Common */

int  webrtc_aec_alloc(struct aec **stp, void **ctx, struct aufilt_prm *prm);

/* [cx] print one line of WebRTC AEC3 internal metrics */
void webrtc_aec_dump_stats(struct aec *aec);

/* [cx] push far-end samples into the capture-clocked ring */
void webrtc_aec_fifo_write(struct aec *aec, const float *sampv, size_t sampc);

/* [cx] pull exactly one block for ProcessReverseStream; zero-filled if the
 *      ring has run dry.  Returns a pointer to blocksize samples. */
const float *webrtc_aec_fifo_read(struct aec *aec);

/* [cx] record one (render, capture) block pair to CX_AEC_DUMP, if enabled */
void webrtc_aec_dump_block(struct aec *aec, const float *ref,
			   const float *cap, size_t sampc);
