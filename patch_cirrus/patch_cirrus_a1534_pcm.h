/* ---- CS4208 live headphone<->speaker auto-switch state ----
 * The captured macOS sequences (play_a1534 / headphones_a1534) only get run at
 * PCM-open time. To switch a *running* stream when the jack is plugged/unplugged
 * we cache the live stream tag+format here and re-point the DMA stream onto the
 * correct converter from the unsolicited jack handler below. */
static unsigned int cs4208_cur_stream_tag;	/* running PCM stream tag (0 = none) */
static unsigned int cs4208_cur_format;		/* running PCM HDA format word */
static int cs4208_cur_hp = -1;			/* last HP jack state (-1 = unknown) */
static struct snd_pcm_substream *cs4208_cur_substream;
static bool cs4208_jackpoll_owned;		/* true when we set jackpoll_interval */
/* HP jack state the headphone path was last set up for by a replay of
 * headphones_a1534(); -1 = unknown, e.g. after the codec slept.  With the
 * route already set up the replay is skipped: the trace cycles the whole
 * codec through D3, which pops into a running capture and resets the headset
 * block. */
static int cs4208_route_hp = -1;
static void cs_4208_rearm_capture_cvt(struct hda_codec *codec, hda_nid_t nid);
struct hda_cvt_setup {
	hda_nid_t nid;
	u8 stream_tag;
	u8 channel_id;
	u16 format_id;
	unsigned char active;   /* cvt is currently used */
	unsigned char dirty;    /* setups should be cleared */
};
static struct hda_cvt_setup *get_hda_cvt_setup_4208(struct hda_codec *codec, hda_nid_t nid);

/* ---- Cold-boot EFI state snapshot (MacBook9,1 / MacBook10,1) ----
 * Across ACPI S3 (S3D3cold), Apple EFI does not re-run on wake and CS4208
 * reverts to silicon defaults (AFG SSID 0x10134208, pin defaults 0x10..0x22,
 * vendor widget 0x24 TDM/routing coefs, and 0x0a channel count 0x00), which
 * setup_a1534()/play_a1534() do not reprogram. Snapshot once at cold boot so
 * any MacBook9,1/10,1 model restores its exact EFI values on S3/S4 wake. */
#define CS4208_PIN_FIRST	0x10
#define CS4208_PIN_LAST		0x22
#define CS4208_PIN_COUNT	(CS4208_PIN_LAST - CS4208_PIN_FIRST + 1)
#define CS4208_COEF_COUNT	0x40
#define CS4208_VERB_SET_SSID_0	0x720

static bool cs4208_boot_saved;
static u32 cs4208_boot_ssid;
static u32 cs4208_boot_pincfg[CS4208_PIN_COUNT];
static u16 cs4208_boot_coefs[CS4208_COEF_COUNT];
static u8 cs4208_boot_cvt0a_ch = 0x03;

static void cs_4208_invalidate_cvt(struct hda_codec *codec, hda_nid_t nid,
				   bool clear_active);
static void cs_4208_apply_route(struct hda_codec *codec, int hp);
static void cs_4208_hp_jack_callback(struct hda_codec *codec,
				     struct hda_jack_callback *cb);

/* HDA SSID (0x720..0x723) and pin config default (0x71c..0x71f) are written
 * one byte at a time via four consecutive verbs. */
static void cs_4208_write_4bytes(struct hda_codec *codec, hda_nid_t nid,
				 unsigned int base_verb, u32 val)
{
	int i;

	for (i = 0; i < 4; i++)
		snd_hda_codec_write(codec, nid, 0, base_verb + i,
				    (val >> (8 * i)) & 0xff);
}

static void cs_4208_save_boot_state(struct hda_codec *codec)
{
	u32 ssid, val;
	int i;

	if (cs4208_boot_saved)
		return;

	snd_hda_codec_write(codec, codec->core.afg, 0,
			    AC_VERB_SET_POWER_STATE, AC_PWRST_D0);
	ssid = snd_hda_codec_read(codec, codec->core.afg, 0,
				  AC_VERB_GET_SUBSYSTEM_ID, 0);
	/* Skip if EFI state was already lost (e.g. re-probed after S3). */
	if (!ssid || ssid == 0x10134208 || ssid == (u32)-1)
		return;

	for (i = 0; i < CS4208_PIN_COUNT; i++) {
		val = snd_hda_codec_read(codec, CS4208_PIN_FIRST + i, 0,
					 AC_VERB_GET_CONFIG_DEFAULT, 0);
		if (val == (u32)-1)
			return;
		cs4208_boot_pincfg[i] = val;
	}

	snd_hda_codec_write(codec, CS4208_VENDOR_NID, 0,
			    AC_VERB_SET_PROC_STATE, 0x01);
	for (i = 0; i < CS4208_COEF_COUNT; i++) {
		val = cs_4208_vendor_coef_get(codec, i);
		if (val == (u32)-1)
			return;
		cs4208_boot_coefs[i] = (u16)val;
	}

	/* 0x0a may still be in D3 at probe; wake it to read the EFI channel
	 * count (default 0x03 = 4-ch TDM to match play_a1534_fmt() 0x4013/0x4033). */
	snd_hda_codec_write(codec, 0x0a, 0, AC_VERB_SET_POWER_STATE, AC_PWRST_D0);
	val = snd_hda_codec_read(codec, 0x0a, 0, AC_VERB_GET_CVT_CHAN_COUNT, 0);
	cs4208_boot_cvt0a_ch = (val > 0 && val <= 7) ? (u8)val : 0x03;
	cs4208_boot_ssid = ssid;
	cs4208_boot_saved = true;
	codec_dbg(codec, "CS4208: saved EFI boot state (ssid=0x%08x, cvt0a_ch=%u)\n",
		  cs4208_boot_ssid, cs4208_boot_cvt0a_ch);
}

static void cs_4208_restore_boot_state(struct hda_codec *codec)
{
	u32 cur;
	int i;

	if (!cs4208_boot_saved)
		return;

	cur = snd_hda_codec_read(codec, codec->core.afg, 0,
				 AC_VERB_GET_SUBSYSTEM_ID, 0);
	if (cur != (u32)-1 && cur != cs4208_boot_ssid)
		cs_4208_write_4bytes(codec, codec->core.afg,
				     CS4208_VERB_SET_SSID_0, cs4208_boot_ssid);

	for (i = 0; i < CS4208_PIN_COUNT; i++) {
		hda_nid_t nid = CS4208_PIN_FIRST + i;
		cur = snd_hda_codec_read(codec, nid, 0,
					 AC_VERB_GET_CONFIG_DEFAULT, 0);
		if (cur != (u32)-1 && cur != cs4208_boot_pincfg[i])
			cs_4208_write_4bytes(codec, nid,
					     AC_VERB_SET_CONFIG_DEFAULT_BYTES_0,
					     cs4208_boot_pincfg[i]);
	}

	snd_hda_codec_write(codec, CS4208_VENDOR_NID, 0,
			    AC_VERB_SET_PROC_STATE, 0x01);
	for (i = 0; i < CS4208_COEF_COUNT; i++) {
		if (i == 0x1f) /* live clock/PLL status register */
			continue;
		cur = cs_4208_vendor_coef_get(codec, i);
		if (cur != (u32)-1 && (u16)cur != cs4208_boot_coefs[i])
			cs_4208_vendor_coef_set(codec, i, cs4208_boot_coefs[i]);
	}

	snd_hda_codec_write(codec, 0x0a, 0, AC_VERB_SET_POWER_STATE, AC_PWRST_D0);
	snd_hda_codec_write(codec, 0x0a, 0, AC_VERB_SET_CVT_CHAN_COUNT,
			    cs4208_boot_cvt0a_ch);
	codec_dbg(codec, "CS4208: restored EFI boot state (ssid=0x%08x, cvt0a_ch=%u)\n",
		  cs4208_boot_ssid, cs4208_boot_cvt0a_ch);
}

/* Set 0x0a 4-ch TDM count before play_a1534_fmt() programs 0x4013/0x4033,
 * and re-apply after in case its D3->D0 toggle clears it. */
static void cs_4208_play_speakers(struct hda_codec *codec, unsigned int spk_fmt)
{
	snd_hda_codec_write(codec, 0x0a, 0, AC_VERB_SET_POWER_STATE, AC_PWRST_D0);
	snd_hda_codec_write(codec, 0x0a, 0, AC_VERB_SET_CVT_CHAN_COUNT,
			    cs4208_boot_cvt0a_ch);
	play_a1534_fmt(codec, spk_fmt);
	snd_hda_codec_write(codec, 0x0a, 0, AC_VERB_SET_CVT_CHAN_COUNT,
			    cs4208_boot_cvt0a_ch);
}

static int cs_4208_playback_pcm_prepare(struct hda_pcm_stream *hinfo,
					struct hda_codec *codec,
					unsigned int stream_tag,
					unsigned int format,
					struct snd_pcm_substream *substream)
{
	struct cs_spec *spec = codec->spec;
	int hp;
	codec_dbg(codec, "cs_4208_playback_pcm_prepare start");
	/* Force a fresh sense (jackpoll is off while idle) and sync hinfo->nid
	 * in case the jack switched mid-stream or across sleep without pcm_open. */
	snd_hda_jack_set_dirty_all(codec);
	hp = snd_hda_jack_detect(codec, 0x10);
	if (hp != cs4208_cur_hp) {
		cs4208_cur_hp = hp;
		cs4208_cur_stream_tag = 0;
		cs_4208_apply_route(codec, hp);
		snd_hda_jack_report_sync(codec);
	}
	hinfo->nid = hp ? 0x02 : 0x04;

	cs4208_cur_stream_tag = stream_tag;	/* cache for live jack re-pointing */
	cs4208_cur_format = format;
	/* play_a1534_fmt()/headphones_a1534() program converters directly behind
	 * HDA core's cache; invalidate so setup_stream always writes live format. */
	cs_4208_invalidate_cvt(codec, hinfo->nid, false);
	snd_hda_codec_setup_stream(codec, hinfo->nid, stream_tag, 0, format);
	if (hinfo->nid == 0x04) {
		/* Program 0x0a 16/24-bit 4-ch TDM format and bind it to the live
		 * stream_tag (play_a1534_fmt() hardcodes stream tag 1). */
		cs_4208_play_speakers(codec, (format & 0x70) == 0x30 ?
					     0x00004033 : 0x00004013);
		if (stream_tag)
			snd_hda_codec_write(codec, 0x0a, 0,
					    AC_VERB_SET_CHANNEL_STREAMID,
					    stream_tag << 4);
	}
	/* Poll 0x10 only while playing (pin 0x10 unsol is unreliable while
	 * active on MacBook10,1) so idle runtime PM power_save still works. */
	if (!READ_ONCE(codec->jackpoll_interval)) {
		unsigned long interval = msecs_to_jiffies(1000);

		cs4208_jackpoll_owned = true;
		WRITE_ONCE(codec->jackpoll_interval, interval);
		schedule_delayed_work(&codec->jackpoll_work, interval);
	}

	if (spec->gen.pcm_playback_hook)
		spec->gen.pcm_playback_hook(hinfo, codec, substream, HDA_GEN_PCM_ACT_PREPARE);

	codec_dbg(codec, "cs_4208_playback_pcm_prepare end");

	return 0;
}

static int cs_4208_playback_pcm_cleanup(struct hda_pcm_stream *hinfo,
					struct hda_codec *codec,
					struct snd_pcm_substream *substream)
{
	//struct cs_spec *spec = codec->spec;
	codec_dbg(codec, "cs_4208_playback_pcm_cleanup start");
	cs4208_cur_stream_tag = 0;	/* no running stream to re-point on jack change */
	cs4208_cur_format = 0;
	cs4208_cur_substream = NULL;
	if (cs4208_jackpoll_owned) {
		cs4208_jackpoll_owned = false;
		WRITE_ONCE(codec->jackpoll_interval, 0);
	}
	/* Clean up both converters in case the route switched mid-stream. */
	snd_hda_codec_cleanup_stream(codec, 0x02);
	snd_hda_codec_cleanup_stream(codec, 0x04);
	codec_dbg(codec, "cs_4208_playback_pcm_cleanup end");

	return 0;
}

// this is very hacky but until get more understanding of what we can do with the 4208 setup
// re-define these from hda_codec.c here
// NOTA BENE - need to check this is consistent with any hda_codec.c updates!!

/*
 * audio-converter setup caches
 */
/* get or create a cache entry for the given audio converter NID */
static struct hda_cvt_setup *
get_hda_cvt_setup_4208(struct hda_codec *codec, hda_nid_t nid)
{
	struct hda_cvt_setup *p;
	int i;

	for (i = 0; i < codec->cvt_setups.used; i++) {
		p = snd_array_elem(&codec->cvt_setups, i);
		if (p->nid == nid)
			return p;
	}
	p = snd_array_new(&codec->cvt_setups);
	if (p)
		p->nid = nid;
	return p;
}

/* Read-only cache invalidation (unlike get_hda_cvt_setup_4208, never calls
 * snd_array_new()). Set clear_active when taking a converter offline. */
static void cs_4208_invalidate_cvt(struct hda_codec *codec, hda_nid_t nid,
				   bool clear_active)
{
	struct hda_cvt_setup *p;
	int i;

	for (i = 0; i < codec->cvt_setups.used; i++) {
		p = snd_array_elem(&codec->cvt_setups, i);
		if (p->nid == nid) {
			p->stream_tag = 0;
			p->channel_id = 0;
			p->format_id = 0;
			if (clear_active)
				p->active = 0;
			return;
		}
	}
}

static int cs_4208_playback_pcm_open(struct hda_pcm_stream *hinfo,
				     struct hda_codec *codec,
				     struct snd_pcm_substream *substream)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	int hp_pin_sense;
	bool jack_changed;
	codec_dbg(codec, "cs_4208_playback_pcm_open start");
	codec_dbg(codec, "playback_pcm_open nid 0x%02x rates 0x%08x formats 0x%016llx\n",hinfo->nid,hinfo->rates,hinfo->formats);

	/* Force a fresh hardware sense (jackpoll is off while idle) and route
	 * via cs_4208_apply_route() so pin 0x1d is muted on headphone open. */
	mutex_lock(&codec->bus->prepare_mutex);
	cs4208_cur_substream = substream;
	snd_hda_jack_set_dirty_all(codec);
	hp_pin_sense = snd_hda_jack_detect(codec, 0x10);
	jack_changed = (hp_pin_sense != cs4208_cur_hp);
	cs4208_cur_hp = hp_pin_sense;
	cs4208_cur_stream_tag = 0;
	if (hp_pin_sense) {
		hinfo->nid = 0x02;
		runtime->hw.rates = SNDRV_PCM_RATE_44100 | SNDRV_PCM_RATE_48000;
		runtime->hw.rate_min = 44100;
		runtime->hw.rate_max = 48000;
		runtime->hw.channels_max = 2;
		runtime->hw.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S32_LE;
	} else {
		hinfo->nid = 0x04;
		runtime->hw.rates = SNDRV_PCM_RATE_44100;
		runtime->hw.rate_min = 44100;
		runtime->hw.rate_max = 44100;
		snd_pcm_hw_constraint_minmax(runtime, SNDRV_PCM_HW_PARAM_RATE, 44100, 44100);
		runtime->hw.channels_max = 4;
		runtime->hw.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S32_LE;
	}
	codec_dbg(codec, "cs_4208_playback_pcm_open hp_pin_sense: %d", hp_pin_sense);
	cs_4208_apply_route(codec, hp_pin_sense);
	mutex_unlock(&codec->bus->prepare_mutex);
	/* Update ALSA/PipeWire jack kctl if an idle plug/unplug missed unsol. */
	if (jack_changed)
		snd_hda_jack_report_sync(codec);
	
	//call_pcm_playback_hook(hinfo, codec, substream, HDA_GEN_PCM_ACT_OPEN);

	//mutex_lock(&gen_spec->pcm_mutex);
	//err = snd_hda_multi_out_analog_open(codec,
						//&spec->multiout, substream,
						//hinfo);
	//if (!err) {
		//spec->active_streams |= 1 << STREAM_MULTI_OUT;
		//call_pcm_playback_hook(hinfo, codec, substream,
					//HDA_GEN_PCM_ACT_OPEN);
	//}
	//mutex_unlock(&gen_spec->pcm_mutex);
	codec_dbg(codec, "cs_4208_playback_pcm_open end");
	return 0;
}

static const struct hda_pcm_stream cs4208_pcm_analog_playback = {
	.substreams = 1,
	.channels_min = 2,
	.channels_max = 4,
	.rates = SNDRV_PCM_RATE_44100 | SNDRV_PCM_RATE_48000,
	.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S32_LE,
	.maxbps = 24,
	.ops = {
 		.open = cs_4208_playback_pcm_open,
		.prepare = cs_4208_playback_pcm_prepare,
		.cleanup = cs_4208_playback_pcm_cleanup,
	},
};

static void cs_4208_fill_pcm_stream_name(char *str, size_t len, const char *sfx,
					 const char *chip_name)
{
	char *p;

	if (*str)
		return;
	strscpy(str, chip_name, len);

	/* drop non-alnum chars after a space */
	for (p = strchr(str, ' '); p; p = strchr(p + 1, ' ')) {
		if (!isalnum(p[1])) {
			*p = 0;
			break;
		}
	}
	strscpy(str, sfx, len);
}

void cs_4208_playback_pcm_hook(struct hda_pcm_stream *hinfo, struct hda_codec *codec, struct snd_pcm_substream *substream, int action)
{

	struct cs_spec *spec = codec->spec;

	// so finally getting a handle on ordering here
	// we need to do the OSX setup in the OPEN section
	// as the generic hda format and stream setup is done BEFORE the PREPARE hook
	// (theres a good chance we only need to do this once at least as long as machine doesnt sleep)
	// (or we could just override the prepare function completely)
	// I now think the noise was caused by mis-match between the stream format and the nid setup format
	// (because the generic setup was done before the OSX setup and the actual streamed format is slightly different)
	// (the hda documentation says these really need to match)
	// It appears the 4208 setup can handle at least some differences in the stream format
	// certainly seems to handle S24_LE or S32_LE differences

	
	if (action == HDA_GEN_PCM_ACT_OPEN) {
		struct hda_cvt_setup *p = NULL;
        	int hp_pin_sense;
        	unsigned int hp_pin;
        	int err;
		codec_dbg(codec, "cs_4208_playback_pcm_hook HDA_GEN_PCM_ACT_OPEN start");

		hp_pin = 0x10; // HP pin is Node 0x10
		hp_pin_sense = snd_hda_jack_detect(codec, hp_pin);
		codec_dbg(codec, "cs_4208_playback_pcm_hook hp_pin_sense: %d", hp_pin_sense);
		//hp_pin_sense = 0;
		//if (hp_pin_sense == 1) { // output to headphones
		//	codec_dbg(codec, "cs_4208_playback_pcm_hook playing to headphones");
		//}
		if (hp_pin_sense == 0) { // output to speakers
			//codec_dbg(codec, "cs_4208_playback_pcm_hook playing to speakers");
        		err = play_a1534(codec);
		}

		//if (!spec->play_init) {
		if (1) {
			//int power_chk = 0;
			struct timespec64 curtim;
			ktime_get_real_ts64(&curtim);
			spec->first_play_time.tv_sec = curtim.tv_sec;
			//cs_4208_play_setup(codec);
			codec_dbg(codec, "cs_4208_playback_pcm_hook BAD setup play called");
			spec->play_init = 1;
			spec->playing = 0;
		}

		// we need to force the stream to be re-set here
		// problem is it appears hda_codec caches the stream format and id and only updates if changed
		// and there doesnt seem to be a good way to force an update
		// problem - the get_hda_cvt_setup function is local to hda_codec

		// this routine doesnt seem to be nid specific - so explicitly fix the known nids here

		p = get_hda_cvt_setup_4208(codec, 0x02);
		codec_dbg(codec, "cs_4208_playback_pcm_hook BAD cvt pointer 0x02 %p", p);

		p->stream_tag = 0;
		p->channel_id = 0;
		p->format_id = 0;

		p = get_hda_cvt_setup_4208(codec, 0x02);

		codec_dbg(codec, "cs_4208_playback_pcm_hook BAD cvt pointer 0x03 %p", p);

		p->stream_tag = 0;
		p->channel_id = 0;
		p->format_id = 0;

		codec_dbg(codec, "cs_4208_playback_pcm_hook HDA_GEN_PCM_ACT_OPEN end");

	} else if (action == HDA_GEN_PCM_ACT_PREPARE) {
		struct timespec64 curtim;
		ktime_get_real_ts64(&curtim);
		codec_dbg(codec, "cs_4208_playback_pcm_hook HDA_GEN_PCM_ACT_PREPARE start");
		codec_dbg(codec, "cs_4208_playback_pcm_hook BAD HOOK PREPARE init %d last %lld cur %lld", spec->play_init,spec->last_play_time.tv_sec,curtim.tv_sec);
		//if (spec->play_init && curtim.tv_sec > (spec->first_play_time.tv_sec + 0))
		//if (spec->play_init) {
		if (1) {
			int power_chk = 0;
        		power_chk = snd_hda_codec_read(codec, codec->core.afg, 0, AC_VERB_GET_POWER_STATE, 0);
			codec_dbg(codec, "cs_4208_playback_pcm_hook BAD power check 0x01 2 %d", power_chk); 
			spec->last_play_time.tv_sec = curtim.tv_sec;
			spec->playing = 1;
		}

		codec_dbg(codec, "cs_4208_playback_pcm_hook HDA_GEN_PCM_ACT_PREPARE end");
	} else if (action == HDA_GEN_PCM_ACT_CLEANUP) {
		int power_chk = 0;
		codec_dbg(codec, "cs_4208_playback_pcm_hook HDA_GEN_PCM_ACT_CLEANUP start");
		power_chk = snd_hda_codec_read(codec, codec->core.afg, 0, AC_VERB_GET_POWER_STATE, 0);
		codec_dbg(codec, "cs_4208_playback_pcm_hook BAD power check 0x01 3 %d", power_chk);
		//if (spec->playing) {
			//cs_4208_play_cleanup(codec);
			codec_dbg(codec, "cs_4208_playback_pcm_hook BAD done play down");
			spec->playing = 0;
		//}
		//cs_4208_play_cleanup(codec);
		power_chk = snd_hda_codec_read(codec, codec->core.afg, 0, AC_VERB_GET_POWER_STATE, 0);
		codec_dbg(codec, "cs_4208_playback_pcm_hook BAD power check 0x01 4 %d", power_chk);
		codec_dbg(codec, "cs_4208_playback_pcm_hook HDA_GEN_PCM_ACT_CLEANUP end");
	}
	//} else if (action == HDA_GEN_PCM_ACT_CLOSE) {
		codec_dbg(codec, "cs_4208_playback_pcm_hook HDA_GEN_PCM_ACT_CLOSE start");
		codec_dbg(codec, "cs_4208_playback_pcm_hook HDA_GEN_PCM_ACT_CLOSE end");
	//}
	codec_dbg(codec, "cs_4208_playback_pcm_hook end");

}

static int cs_4208_build_controls_explicit(struct hda_codec *codec)
{
	int retval;
	codec_dbg(codec, "cs_4208_build_controls_explicit start");

	// Without this, no capture / mic mixer controls get created, ALSA never
	// selects an ADC for input, so the capture stream stays silent. We let
	// the generic builder create the standard set; speaker output still goes
	// through our custom playback PCM regardless.
	retval = snd_hda_gen_build_controls(codec);
	if (retval < 0)
		return retval;

	/* Register the HP-jack callback once per probe (not in init_explicit,
	 * which runs on every resume and would reset cs4208_cur_hp). */
	cs4208_cur_hp = -1;
	snd_hda_jack_detect_enable_callback(codec, 0x10, cs_4208_hp_jack_callback);

	codec_dbg(codec, "cs_4208_build_controls_explicit end");
	return 0;
}

static const struct snd_pcm_chmap_elem cs4208_a1534_chmaps[] = {
	{ .channels = 2,
	  .map = { SNDRV_CHMAP_FL, SNDRV_CHMAP_FR } },
	{ .channels = 4,
	  .map = { SNDRV_CHMAP_FL, SNDRV_CHMAP_RR,
		   SNDRV_CHMAP_RL, SNDRV_CHMAP_FR } },
	{ }
};

int cs_4208_build_pcms_explicit(struct hda_codec *codec)
{
	int retval;

	struct cs_spec *spec = codec->spec;
	struct hda_gen_spec *gen_spec = &(spec->gen);
	struct hda_pcm *info;

	codec_dbg(codec, "cs_4208_build_pcms_explicit start");

	// Let the generic builder set up everything (including the capture stream
	// for the internal/external mic). Without this we get no capture device
	// at all — speakers may work but mic is dead. We then override only the
	// analog playback stream below with the leifliddy custom config.
	retval = snd_hda_gen_build_pcms(codec);
	if (retval < 0)
		return retval;

	cs_4208_fill_pcm_stream_name(gen_spec->stream_name_analog,
					sizeof(gen_spec->stream_name_analog),
					" Analog", codec->core.chip_name);
	info = gen_spec->pcm_rec[0];
	if (!info)
		return -ENOMEM;

	info->stream[SNDRV_PCM_STREAM_PLAYBACK] = cs4208_pcm_analog_playback;
	info->stream[SNDRV_PCM_STREAM_PLAYBACK].nid = 0x04; // 0x04 is for speakers 0x02 is for headphones
	info->stream[SNDRV_PCM_STREAM_PLAYBACK].channels_max = 4;
	info->stream[SNDRV_PCM_STREAM_PLAYBACK].chmap = cs4208_a1534_chmaps;

	info->pcm_type = HDA_PCM_TYPE_AUDIO;

	codec_dbg(codec, "cs_4208_build_pcms_explicit end");
	return retval;
}

/*
void cs_4208_jack_unsol_event(struct hda_codec *codec, unsigned int res)
{
	struct hda_jack_tbl *event;
	int tag = (res >> AC_UNSOL_RES_TAG_SHIFT) & 0x7f;

	dev_info(hda_codec_dev(codec), "cs_4208_jack_unsol_event 0x%08x tag 0x%02x\n",res,tag);

	event = snd_hda_jack_tbl_get_from_tag(codec, tag, 0);
        if (!event)
		return;
	event->jack_dirty = 1;

	//call_jack_callback(codec, event);
	snd_hda_jack_report_sync(codec);
}
*/

#define cs_4208_free            snd_hda_gen_free

/* headphones_a1534()/play_a1534() cycle the AFG through D3, which clears the
 * stream id of the capture converters while the core's hda_cvt_setup cache
 * still believes the tag is programmed. Re-arm the cache and, for a live
 * capture stream, reprogram the converter so the mic keeps recording. */
static void cs_4208_rearm_capture_cvt(struct hda_codec *codec, hda_nid_t nid)
{
	struct hda_cvt_setup *p = get_hda_cvt_setup_4208(codec, nid);
	unsigned int tag, fmt;

	if (!p)
		return;
	tag = p->stream_tag;
	fmt = p->format_id;
	p->stream_tag = 0; p->channel_id = 0; p->format_id = 0;
	if (p->active && tag) {
		codec_dbg(codec, "cs_4208_rearm_capture_cvt nid 0x%02x tag=%u fmt=0x%x", nid, tag, fmt);
		snd_hda_codec_setup_stream(codec, nid, tag, 0, fmt);
	}
}

static int cs_4208_suspend(struct hda_codec *codec)
{
	cs4208_route_hp = -1;
	return 0;
}

/* Caller must hold codec->bus->prepare_mutex or run during codec resume. */
static void cs_4208_apply_route(struct hda_codec *codec, int hp)
{
	if (hp) {				/* headphones plugged */
		bool replay = cs4208_route_hp != 1;

		if (replay) {
			headphones_a1534(codec);
			cs4208_route_hp = 1;
			/* the trace cycled the AFG through D3: a running capture
			 * has lost its stream tag, see cs_4208_rearm_capture_cvt() */
			cs_4208_rearm_capture_cvt(codec, 0x06);	/* internal mic ADC */
			cs_4208_rearm_capture_cvt(codec, 0x07);	/* external mic ADC */
		}
		if (cs4208_cur_stream_tag) {
			/* Invalidate the cached converter setup so setup_stream
			 * actually reprograms the live format - otherwise 0x02
			 * keeps headphones_a1534()'s hardcoded format and plays
			 * loud garbage until PipeWire's own reopen fixes it. */
			cs_4208_invalidate_cvt(codec, 0x02, false);
			snd_hda_codec_setup_stream(codec, 0x02,
						   cs4208_cur_stream_tag, 0,
						   cs4208_cur_format);
		}
		/* Silence the speaker by disabling its output pin (0x1d) without
		 * touching the converters/stream the headphones now use.
		 * play_a1534() re-enables 0x1d on the way back to speakers. */
		snd_hda_codec_write(codec, 0x1d, 0,
				    AC_VERB_SET_PIN_WIDGET_CONTROL, 0x00);
	} else {				/* back to speakers */
		/* Disconnect HP DAC 0x02 and mute pin 0x10 first: leaving 0x02
		 * in D0 on the live stream silences digital speaker converter 0x0a. */
		snd_hda_codec_write(codec, 0x02, 0, AC_VERB_SET_CHANNEL_STREAMID, 0x00);
		snd_hda_codec_write(codec, 0x02, 0, AC_VERB_SET_POWER_STATE, AC_PWRST_D3);
		snd_hda_codec_write(codec, 0x10, 0, AC_VERB_SET_PIN_WIDGET_CONTROL, 0x00);
		cs_4208_invalidate_cvt(codec, 0x02, true);
		cs4208_route_hp = 0;

		if (cs4208_cur_stream_tag && !(cs4208_cur_format & (1 << 14))) {
			if (cs4208_cur_substream)
				snd_pcm_stop_xrun(cs4208_cur_substream);
			return;
		}
		cs_4208_play_speakers(codec, (cs4208_cur_format & 0x70) == 0x30 ?
					     0x00004033 : 0x00004013);
		cs_4208_rearm_capture_cvt(codec, 0x06);
		cs_4208_rearm_capture_cvt(codec, 0x07);
		if (cs4208_cur_stream_tag) {
			snd_hda_codec_write(codec, 0x0a, 0,
					    AC_VERB_SET_CHANNEL_STREAMID,
					    cs4208_cur_stream_tag << 4);
			cs_4208_invalidate_cvt(codec, 0x04, false);
			snd_hda_codec_setup_stream(codec, 0x04,
						   cs4208_cur_stream_tag, 0,
						   cs4208_cur_format);
		}
	}
}

/* Unsolicited/polled HP-jack handler: re-route speaker<->headphone for a
 * *running* stream. Skip during PM transitions (cs_4208_resume() handles
 * routing while in_pm is set) and power up before taking prepare_mutex to
 * avoid deadlocking if an unsol event wakes a runtime-suspended codec. */
static void cs_4208_hp_jack_callback(struct hda_codec *codec,
				     struct hda_jack_callback *cb)
{
	int hp;

	if (snd_hdac_is_in_pm(&codec->core))
		return;
	if (snd_hda_power_up(codec) < 0)
		goto out_pm;
	mutex_lock(&codec->bus->prepare_mutex);
	hp = snd_hda_jack_detect(codec, 0x10);
	codec_dbg(codec, "cs_4208_hp_jack_callback hp=%d (prev=%d) tag=%u",
		  hp, cs4208_cur_hp, cs4208_cur_stream_tag);
	if (hp != cs4208_cur_hp) {
		cs4208_cur_hp = hp;
		cs_4208_apply_route(codec, hp);
	}
	mutex_unlock(&codec->bus->prepare_mutex);
out_pm:
	snd_hda_power_down(codec);
}

static int cs_4208_init_explicit(struct hda_codec *codec)
{
	int retval;
	codec_dbg(codec, "cs_4208_init_explicit start");

	/* Keep the standard Cirrus initialization in the custom path.  Besides
	 * configuring the generic input/output routes, cs_init() restores the
	 * CS4208 vendor coefficients and GPIO state expected after boot/resume. */
	retval = cs_init(codec);
	if (retval < 0)
		return retval;

	codec_dbg(codec, "cs_4208_init_explicit end");
	return 0;
}

static void cs_4208_free_explicit(struct hda_codec *codec)
{
	/* Stop active jackpoll before freeing spec (required on < 6.17 unbind),
	 * and delegate to cs_free() so hda_gen allocations do not leak. */
	if (cs4208_jackpoll_owned) {
		cs4208_jackpoll_owned = false;
		WRITE_ONCE(codec->jackpoll_interval, 0);
	}
	cancel_delayed_work_sync(&codec->jackpoll_work);
	cs4208_cur_stream_tag = 0;
	cs4208_cur_format = 0;
	cs4208_cur_hp = -1;
	cs4208_route_hp = -1;
	cs4208_cur_substream = NULL;
	cs_free(codec);
}

static int cs_4208_resume(struct hda_codec *codec)
{
	int pm_event = codec->core.dev.power.power_state.event;
	bool system_sleep = (pm_event != PM_EVENT_ON && pm_event != PM_EVENT_THAW);
	int err, hp;

	/* Replay EFI boot-state restore + setup_a1534() only after S3/S4 sleep,
	 * skipping plain runtime resume (PM_EVENT_ON) and S4 image save thaw
	 * (PM_EVENT_THAW). Also check for a reset AFG SSID in case the codec
	 * lost power without a sleep event (or on older kernels). */
	if (!system_sleep && cs4208_boot_saved) {
		u32 cur_ssid = snd_hda_codec_read(codec, codec->core.afg, 0,
						  AC_VERB_GET_SUBSYSTEM_ID, 0);
		if (cur_ssid != (u32)-1 && cur_ssid != cs4208_boot_ssid)
			system_sleep = true;
	}

	if (system_sleep) {
		/* Mirror the cold-boot probe order: restore EFI state and run
		 * setup_a1534() before cs_init() and regmap sync. */
		cs_4208_restore_boot_state(codec);
		cs4208_route_hp = -1;
		setup_a1534(codec);
		/* setup_a1534() ends by putting AFG (0x01) into D3. */
		snd_hda_codec_write(codec, codec->core.afg, 0,
				    AC_VERB_SET_POWER_STATE, AC_PWRST_D0);
	}

	err = cs_4208_init_explicit(codec);
	if (err < 0)
		return err;

	snd_hda_regmap_sync(codec);

	/* Re-sense pin 0x10 and apply jack-aware routing so waking with
	 * headphones plugged in does not force playback back to speakers. */
	snd_hda_jack_set_dirty_all(codec);
	hp = snd_hda_jack_detect(codec, 0x10);
	if (system_sleep || hp != cs4208_cur_hp) {
		cs4208_cur_hp = hp;
		cs_4208_apply_route(codec, hp);
	}

	return 0;
}

// real def is CONFIG_PM
static const struct hda_codec_ops cs_4208_patch_ops_explicit = {
	.build_controls = cs_4208_build_controls_explicit,
	.build_pcms = cs_4208_build_pcms_explicit,
	.init = cs_4208_init_explicit,
	.free = cs_4208_free_explicit,
	.unsol_event = snd_hda_jack_unsol_event,
	/* cs_alloc_spec() enables per-widget power saving.  Preserve the generic
	 * stream callback so capture wakes ADC 0x06 before programming its stream
	 * tag and format; without it the ADC remains in D3 and DMA never advances. */
	.stream_pm = snd_hda_gen_stream_pm,
	.suspend = cs_4208_suspend,
	.resume = cs_4208_resume,
};
