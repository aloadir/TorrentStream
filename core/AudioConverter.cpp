#include "AudioConverter.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}
#include <algorithm>
#include <atomic>
#include <cstring>

namespace ts {
namespace {

std::atomic<bool> appleFailed{false}; // the encoder of iOS gave an error: do not try it again

AVCodecID codecFor(std::string const& c, int bits) {
	auto is = [&](char const* s) { return c.compare(0, strlen(s), s) == 0; };
	if (is("A_FLAC")) return AV_CODEC_ID_FLAC;
	if (is("A_EAC3")) return AV_CODEC_ID_EAC3;
	if (is("A_AC3")) return AV_CODEC_ID_AC3;
	if (is("A_DTS")) return AV_CODEC_ID_DTS;
	if (is("A_OPUS")) return AV_CODEC_ID_OPUS;
	if (is("A_VORBIS")) return AV_CODEC_ID_VORBIS;
	if (is("A_TRUEHD")) return AV_CODEC_ID_TRUEHD;
	if (is("A_MLP")) return AV_CODEC_ID_MLP;
	if (is("A_MPEG/L3")) return AV_CODEC_ID_MP3;
	if (is("A_MPEG/L2")) return AV_CODEC_ID_MP2;
	if (is("A_PCM/FLOAT") && bits == 32) return AV_CODEC_ID_PCM_F32LE;
	if (is("A_PCM/INT/BIG") && bits == 16) return AV_CODEC_ID_PCM_S16BE;
	if (is("A_PCM/INT/LIT")) return bits == 16 ? AV_CODEC_ID_PCM_S16LE : bits == 24 ? AV_CODEC_ID_PCM_S24LE
		: bits == 32 ? AV_CODEC_ID_PCM_S32LE : AV_CODEC_ID_NONE;
	return AV_CODEC_ID_NONE;
}

} // namespace

struct AudioConverter::Impl {
	AVCodecContext *dec = nullptr, *enc = nullptr;
	SwrContext* swr = nullptr;
	AVAudioFifo* fifo = nullptr;
	AVFrame *in = nullptr, *out = nullptr;
	AVPacket* pkt = nullptr;
	int swrRate = 0, swrFormat = -1;
	AVChannelLayout swrLayout;
	int rate = 48000;
	bool started = false;
	bool restarted = false;      // the encoder must be opened again
	std::int64_t base = 0;       // time of the first sample, ns
	std::int64_t received = 0;   // samples put in the queue
	std::int64_t encoded = 0;    // samples given to the encoder

	Impl() { memset(&swrLayout, 0, sizeof(swrLayout)); }
	~Impl() {
		avcodec_free_context(&dec);
		avcodec_free_context(&enc);
		swr_free(&swr);
		if (fifo) av_audio_fifo_free(fifo);
		av_frame_free(&in);
		av_frame_free(&out);
		av_packet_free(&pkt);
		av_channel_layout_uninit(&swrLayout);
	}

	// First the encoder of iOS, which is much lighter; then the one that comes with FFmpeg.
	bool openEncoder() {
		for (char const* name : {"aac_at", "aac"}) {
			AVCodec const* e = avcodec_find_encoder_by_name(name);
			bool const apple = strcmp(name, "aac_at") == 0;
			if (!e || (apple && appleFailed)) continue;
			avcodec_free_context(&enc);
			enc = avcodec_alloc_context3(e);
			if (!enc) return false;
			enc->sample_rate = rate;
			enc->sample_fmt = apple ? AV_SAMPLE_FMT_S16 : AV_SAMPLE_FMT_FLTP;
			enc->bit_rate = 160000;
			av_channel_layout_default(&enc->ch_layout, 2);
			if (!apple) {
				av_opt_set(enc->priv_data, "aac_coder", "fast", 0);
				// Extras that save a few bits but cost much time; the iPad 2 needs the time.
				for (char const* o : {"aac_tns", "aac_ms", "aac_is", "aac_pns", "aac_pred", "aac_ltp"}) av_opt_set_int(enc->priv_data, o, 0, 0);
			}
			if (avcodec_open2(enc, e, nullptr) >= 0 && enc->frame_size == 1024) return true;
			if (apple) appleFailed = true;
		}
		return false;
	}

	// Gives one block to the encoder; changes to the other encoder if the one of iOS fails.
	bool send(AVFrame* f) {
		int r = avcodec_send_frame(enc, f);
		if (r >= 0) return true;
		if (strcmp(enc->codec->name, "aac_at") != 0) return false;
		appleFailed = true;
		restarted = true;
		return false;
	}

	void encode(bool all, std::vector<AudioFrame>& result) {
		while (av_audio_fifo_size(fifo) >= enc->frame_size || (all && av_audio_fifo_size(fifo) > 0)) {
			av_frame_unref(out);
			out->nb_samples = std::min(av_audio_fifo_size(fifo), enc->frame_size);
			out->format = AV_SAMPLE_FMT_FLTP;
			out->sample_rate = rate;
			av_channel_layout_copy(&out->ch_layout, &enc->ch_layout);
			if (av_frame_get_buffer(out, 0) < 0) return;
			av_audio_fifo_read(fifo, reinterpret_cast<void**>(out->data), out->nb_samples);
			out->pts = encoded;
			encoded += out->nb_samples;
			if (enc->sample_fmt == AV_SAMPLE_FMT_S16 && !toS16()) return;
			if (!send(out)) return;
			packets(result);
		}
		if (all) { avcodec_send_frame(enc, nullptr); packets(result); }
	}

	void packets(std::vector<AudioFrame>& result) {
		while (avcodec_receive_packet(enc, pkt) == 0) {
			if (pkt->pts >= 0) { // the first one only warms up the decoder
				AudioFrame f;
				f.pts = base + pkt->pts * 1000000000ll / rate;
				f.data.assign(reinterpret_cast<char*>(pkt->data), size_t(pkt->size));
				result.push_back(std::move(f));
			}
			av_packet_unref(pkt);
		}
	}

	bool toS16() {
		AVFrame* f = av_frame_alloc();
		if (!f) return false;
		f->nb_samples = out->nb_samples;
		f->format = AV_SAMPLE_FMT_S16;
		f->sample_rate = rate;
		f->pts = out->pts;
		av_channel_layout_copy(&f->ch_layout, &out->ch_layout);
		if (av_frame_get_buffer(f, 0) < 0) { av_frame_free(&f); return false; }
		float const* l = reinterpret_cast<float const*>(out->data[0]);
		float const* r = reinterpret_cast<float const*>(out->data[1]);
		std::int16_t* o = reinterpret_cast<std::int16_t*>(f->data[0]);
		for (int i = 0; i < f->nb_samples; ++i) {
			o[2 * i] = std::int16_t(std::max(-1.f, std::min(1.f, l[i])) * 32767.f);
			o[2 * i + 1] = std::int16_t(std::max(-1.f, std::min(1.f, r[i])) * 32767.f);
		}
		av_frame_free(&out);
		out = f;
		return true;
	}

	bool prepare() {
		if (swr && swrRate == in->sample_rate && swrFormat == in->format && !av_channel_layout_compare(&swrLayout, &in->ch_layout)) return true;
		swr_free(&swr);
		AVChannelLayout layout;
		memset(&layout, 0, sizeof(layout));
		if (in->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) av_channel_layout_default(&layout, in->ch_layout.nb_channels);
		else av_channel_layout_copy(&layout, &in->ch_layout);
		int r = swr_alloc_set_opts2(&swr, &enc->ch_layout, AV_SAMPLE_FMT_FLTP, rate, &layout, AVSampleFormat(in->format), in->sample_rate, 0, nullptr);
		av_channel_layout_uninit(&layout);
		if (r < 0 || swr_init(swr) < 0) { swr_free(&swr); return false; }
		swrRate = in->sample_rate;
		swrFormat = in->format;
		av_channel_layout_uninit(&swrLayout);
		av_channel_layout_copy(&swrLayout, &in->ch_layout);
		return true;
	}

	void silence(int samples) {
		std::vector<float> zero(size_t(samples), 0.f);
		void* planes[2] = {zero.data(), zero.data()};
		av_audio_fifo_write(fifo, planes, samples);
		received += samples;
	}

	void decoded(std::int64_t time) {
		if (!prepare()) return;
		if (!started) { started = true; base = time; }
		// Keep the sound in step with the picture if something is missing in the file.
		std::int64_t late = time - (base + received * 1000000000ll / rate);
		if (late > 80000000 && late < 20000000000ll) silence(int(late * rate / 1000000000ll));
		int room = swr_get_out_samples(swr, in->nb_samples);
		if (room <= 0) return;
		std::vector<float> l(static_cast<size_t>(room)), r(static_cast<size_t>(room));
		uint8_t* planes[2] = {reinterpret_cast<uint8_t*>(l.data()), reinterpret_cast<uint8_t*>(r.data())};
		int n = swr_convert(swr, planes, room, const_cast<uint8_t const**>(in->extended_data), in->nb_samples);
		if (n <= 0) return;
		av_audio_fifo_write(fifo, reinterpret_cast<void**>(planes), n);
		received += n;
	}
};

AudioConverter::AudioConverter() : d(new Impl) {}
AudioConverter::~AudioConverter() {}

bool AudioConverter::supported(std::string const& c) {
	for (int bits : {16, 24, 32}) if (codecFor(c, bits) != AV_CODEC_ID_NONE) return true;
	return false;
}

bool AudioConverter::open(std::string const& codec, std::string const& priv, int rate, int channels, int bits) {
	av_log_set_level(AV_LOG_QUIET);
	AVCodec const* decoder = avcodec_find_decoder(codecFor(codec, bits));
	if (!decoder || channels < 1 || channels > 64) return false;
	d->dec = avcodec_alloc_context3(decoder);
	d->in = av_frame_alloc();
	d->out = av_frame_alloc();
	d->pkt = av_packet_alloc();
	if (!d->dec || !d->in || !d->out || !d->pkt) return false;
	d->dec->sample_rate = rate;
	av_channel_layout_default(&d->dec->ch_layout, channels);
	if (!priv.empty()) {
		d->dec->extradata = static_cast<uint8_t*>(av_mallocz(priv.size() + AV_INPUT_BUFFER_PADDING_SIZE));
		if (!d->dec->extradata) return false;
		memcpy(d->dec->extradata, priv.data(), priv.size());
		d->dec->extradata_size = int(priv.size());
	}
	// These can give stereo directly, with less work than decoding 5.1 and mixing it.
	if (channels > 2) av_opt_set(d->dec->priv_data, "downmix", "stereo", 0);
	if (avcodec_open2(d->dec, decoder, nullptr) < 0) return false;
	d->rate = rate == 44100 || rate == 32000 ? rate : 48000;
	if (!d->openEncoder()) return false;
	d->fifo = av_audio_fifo_alloc(AV_SAMPLE_FMT_FLTP, 2, 8192);
	return d->fifo != nullptr;
}

char const* AudioConverter::encoderName() const { return strcmp(d->enc->codec->name, "aac_at") == 0 ? "iOS" : "FFmpeg"; }
AacInfo AudioConverter::info() const { return makeAacInfo(d->rate, 2); }

void AudioConverter::add(std::string const& data, std::int64_t time, std::vector<AudioFrame>& out) {
	if (!d->enc) return;
	if (data.empty() || av_new_packet(d->pkt, int(data.size())) < 0) return;
	memcpy(d->pkt->data, data.data(), data.size());
	int r = avcodec_send_packet(d->dec, d->pkt);
	av_packet_unref(d->pkt);
	if (r < 0) return;
	bool first = true;
	while (avcodec_receive_frame(d->dec, d->in) == 0) {
		std::int64_t t = first ? time : d->base + d->received * 1000000000ll / d->rate;
		first = false;
		d->decoded(t);
		av_frame_unref(d->in);
	}
	d->encode(false, out);
	if (d->restarted) {
		d->restarted = false;
		// Same times as before: only the block that failed is lost.
		d->base += d->encoded * 1000000000ll / d->rate;
		d->received -= d->encoded;
		d->encoded = 0;
		if (d->openEncoder()) d->encode(false, out);
	}
}

void AudioConverter::finish(std::vector<AudioFrame>& out) { d->encode(true, out); }

} // namespace ts
