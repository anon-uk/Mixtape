#include "headers.hpp"

#define BUFFER_SIZE 180

ndspWaveBuf util_ndsp_buffer[24][BUFFER_SIZE];
double util_ndsp_buffer_timestamp[24][BUFFER_SIZE]; // {pts, sample rate}
static int util_ndsp_buffer_ch[24][BUFFER_SIZE];
static Mutex speaker_buf_lock;

void Util_speaker_init(int play_ch, int music_ch, int sample_rate) {
	float mix[12] = {
	    1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	};

	speaker_buf_lock.lock();
	ndspChnReset(play_ch);
	ndspChnWaveBufClear(play_ch);
	for (int i = 0; i < BUFFER_SIZE; i++) {
		if (util_ndsp_buffer[play_ch][i].data_vaddr) {
			linearFree_concurrent((void *)util_ndsp_buffer[play_ch][i].data_vaddr);
		}
	}
	ndspChnSetMix(play_ch, mix);
	if (music_ch == 2) {
		ndspChnSetFormat(play_ch, NDSP_FORMAT_STEREO_PCM16);
		ndspSetOutputMode(NDSP_OUTPUT_STEREO);
	} else {
		ndspChnSetFormat(play_ch, NDSP_FORMAT_MONO_PCM16);
		ndspSetOutputMode(NDSP_OUTPUT_MONO);
	}

	ndspChnSetInterp(play_ch, NDSP_INTERP_LINEAR);
	ndspChnSetRate(play_ch, sample_rate);
	memset(util_ndsp_buffer[play_ch], 0, sizeof(util_ndsp_buffer[play_ch]));
	for (int i = 0; i < BUFFER_SIZE; i++) {
		util_ndsp_buffer[play_ch][i].data_vaddr = NULL;
		util_ndsp_buffer_ch[play_ch][i] = music_ch;
	}
	speaker_buf_lock.unlock();
}

Result_with_string Util_speaker_add_buffer(int play_ch, int music_ch, u8 *buffer, int size, double pts) {
	Result_with_string result;
	speaker_buf_lock.lock();
	int free_queue = -1;

	for (int i = 0; i < BUFFER_SIZE; i++) {
		if (util_ndsp_buffer[play_ch][i].status == NDSP_WBUF_FREE ||
		    util_ndsp_buffer[play_ch][i].status == NDSP_WBUF_DONE) {
			free_queue = i;
			break;
		}
	}

	if (free_queue == -1) {
		speaker_buf_lock.unlock();
		result.code = DEF_ERR_OTHER;
		result.string = "[Error] Queues are full ";
		return result;
	}

	linearFree_concurrent((void *)util_ndsp_buffer[play_ch][free_queue].data_vaddr);
	util_ndsp_buffer[play_ch][free_queue].data_vaddr = NULL;
	util_ndsp_buffer[play_ch][free_queue].data_vaddr = (u8 *)linearAlloc_concurrent(size * music_ch);
	if (util_ndsp_buffer[play_ch][free_queue].data_vaddr == NULL) {
		speaker_buf_lock.unlock();
		result.code = DEF_ERR_OUT_OF_LINEAR_MEMORY;
		result.string = DEF_ERR_OUT_OF_LINEAR_MEMORY_STR;
		return result;
	}

	memcpy((void *)util_ndsp_buffer[play_ch][free_queue].data_vaddr, buffer, size * music_ch);

	util_ndsp_buffer[play_ch][free_queue].nsamples = size / 2;
	util_ndsp_buffer_ch[play_ch][free_queue] = music_ch;
	ndspChnWaveBufAdd(play_ch, &util_ndsp_buffer[play_ch][free_queue]);

	util_ndsp_buffer_timestamp[play_ch][free_queue] = pts;
	speaker_buf_lock.unlock();
	return result;
}

double Util_speaker_get_current_timestamp(int play_ch, int sample_rate) {
	if (!Util_speaker_is_playing(play_ch)) {
		return -1;
	}
	double queued_min = INFINITY;
	for (int i = 0; i < BUFFER_SIZE; i++) {
		if (util_ndsp_buffer[play_ch][i].status == NDSP_WBUF_PLAYING) {
			return util_ndsp_buffer_timestamp[play_ch][i] + (double)ndspChnGetSamplePos(play_ch) / sample_rate;
		}
		if (util_ndsp_buffer[play_ch][i].status == NDSP_WBUF_QUEUED) {
			queued_min = std::min(queued_min, util_ndsp_buffer_timestamp[play_ch][i]);
		}
	}
	if (queued_min != INFINITY) {
		return queued_min;
	}
	// weired...
	if (!Util_speaker_is_playing(play_ch)) {
		return -1;
	}
	// really weired...
	logger.error("speaker", "unexpected behavior in get_current_timestamp");
	return -1;
}

bool Util_speaker_get_live_pcm(int play_ch, float *out_mono, int count, int step) {
	if (play_ch < 0 || play_ch >= 24 || !out_mono || count <= 0 || step < 1) {
		return false;
	}
	if (!Util_speaker_is_playing(play_ch) || Util_speaker_is_paused(play_ch)) {
		return false;
	}

	speaker_buf_lock.lock();
	int slot = -1;
	int start_sample = 0;
	int queued_slot = -1;
	double queued_min = INFINITY;

	for (int i = 0; i < BUFFER_SIZE; i++) {
		const auto &wb = util_ndsp_buffer[play_ch][i];
		if (!wb.data_vaddr || wb.nsamples == 0) {
			continue;
		}
		if (wb.status == NDSP_WBUF_PLAYING) {
			slot = i;
			start_sample = (int)ndspChnGetSamplePos(play_ch);
			break;
		}
		if (wb.status == NDSP_WBUF_QUEUED && util_ndsp_buffer_timestamp[play_ch][i] < queued_min) {
			queued_min = util_ndsp_buffer_timestamp[play_ch][i];
			queued_slot = i;
		}
	}
	if (slot == -1) {
		slot = queued_slot;
		start_sample = 0;
	}
	if (slot == -1) {
		speaker_buf_lock.unlock();
		return false;
	}

	const auto &wb = util_ndsp_buffer[play_ch][slot];
	int total_samples = (int)wb.nsamples;
	int ch = util_ndsp_buffer_ch[play_ch][slot];
	if (ch < 1) {
		ch = 1;
	}
	int span = count * step;
	if (start_sample < 0) {
		start_sample = 0;
	}
	if (start_sample + span > total_samples) {
		start_sample = std::max(0, total_samples - span);
	}

	const int16_t *pcm = reinterpret_cast<const int16_t *>(wb.data_vaddr);
	for (int k = 0; k < count; k++) {
		int fi = start_sample + k * step;
		if (fi < total_samples) {
			if (ch == 1) {
				out_mono[k] = (float)pcm[fi] * (1.0f / 32768.0f);
			} else {
				int base = fi * ch;
				out_mono[k] = ((float)pcm[base] + (float)pcm[base + 1]) * (0.5f / 32768.0f);
			}
		} else {
			out_mono[k] = 0.0f;
		}
	}
	speaker_buf_lock.unlock();
	return true;
}

void Util_speaker_clear_buffer(int play_ch) {
	ndspChnWaveBufClear(play_ch);
	while (Util_speaker_is_playing(play_ch)) {
		usleep(10000);
	}
	speaker_buf_lock.lock();
	for (int i = 0; i < BUFFER_SIZE; i++) {
		util_ndsp_buffer[play_ch][i].status = NDSP_WBUF_FREE;
		util_ndsp_buffer_timestamp[play_ch][i] = 0.0;
	}
	speaker_buf_lock.unlock();
}

void Util_speaker_pause(int play_ch) { ndspChnSetPaused(play_ch, true); }

void Util_speaker_resume(int play_ch) { ndspChnSetPaused(play_ch, false); }

bool Util_speaker_is_paused(int play_ch) { return ndspChnIsPaused(play_ch); }

bool Util_speaker_is_playing(int play_ch) { return ndspChnIsPlaying(play_ch); }

void Util_speaker_exit(int play_ch) {
	speaker_buf_lock.lock();
	ndspChnWaveBufClear(play_ch);
	ndspChnSetPaused(play_ch, false);
	for (int i = 0; i < BUFFER_SIZE; i++) {
		linearFree_concurrent((void *)util_ndsp_buffer[play_ch][i].data_vaddr);
		util_ndsp_buffer[play_ch][i].data_vaddr = NULL;
	}
	speaker_buf_lock.unlock();
}

bool Util_speaker_is_buffer_empty(int play_ch) {
	for (int i = 0; i < BUFFER_SIZE; i++) {
		if (util_ndsp_buffer[play_ch][i].status == NDSP_WBUF_QUEUED ||
		    util_ndsp_buffer[play_ch][i].status == NDSP_WBUF_PLAYING) {
			return false;
		}
	}
	return true;
}
