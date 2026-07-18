/*
 * AdPlug demuxer through adplug_ffmpeg_wrapper
 *
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include <stdint.h>

#include <adplug_wrapper.h>

#include "libavutil/avstring.h"
#include "libavutil/channel_layout.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "avformat.h"
#include "demux.h"
#include "internal.h"

typedef struct AdPlugContext {
    const AVClass *class;
    AdPlugDecoder *decoder;
    int sample_rate;
    int channels;
    int subsong;
    int packet_frames;
    int max_duration_ms;
    int64_t next_pts;
} AdPlugContext;

#define OFFSET(x) offsetof(AdPlugContext, x)
#define A AV_OPT_FLAG_AUDIO_PARAM
#define D AV_OPT_FLAG_DECODING_PARAM
static const AVOption options[] = {
    { "sample_rate",  "set sample rate",          OFFSET(sample_rate),     AV_OPT_TYPE_INT, { .i64 = 48000 }, 8000, 384000, A | D },
    { "channels",     "set channel count",        OFFSET(channels),        AV_OPT_TYPE_INT, { .i64 = 2 },     1,    2,      A | D },
    { "subsong",      "set zero-based subsong",   OFFSET(subsong),         AV_OPT_TYPE_INT, { .i64 = 0 },     0,    INT_MAX,A | D },
    { "packet_frames","set packet frame count",   OFFSET(packet_frames),   AV_OPT_TYPE_INT, { .i64 = 1024 },  1,    65536,  A | D },
    { "max_duration", "set maximum duration in ms", OFFSET(max_duration_ms), AV_OPT_TYPE_INT, { .i64 = 300000 }, 1, 3600000, A | D },
    { NULL }
};

static void add_meta(AVFormatContext *s, const char *name, const char *value)
{
    if (value && value[0])
        av_dict_set(&s->metadata, name, value, 0);
}

static int read_all_input(AVFormatContext *s, uint8_t **out_buf, int64_t *out_size)
{
    int64_t size = avio_size(s->pb);
    uint8_t *buf = NULL;
    int ret;

    if (size <= 0 || size > INT_MAX)
        return AVERROR_INVALIDDATA;

    buf = av_malloc(size);
    if (!buf)
        return AVERROR(ENOMEM);

    ret = avio_read(s->pb, buf, size);
    if (ret < 0) {
        av_free(buf);
        return ret;
    }
    if (ret != size) {
        av_free(buf);
        return AVERROR_INVALIDDATA;
    }

    *out_buf = buf;
    *out_size = size;
    return 0;
}

static int read_header_adplug(AVFormatContext *s)
{
    AdPlugContext *adplug = s->priv_data;
    AVStream *st;
    uint8_t *buf = NULL;
    int64_t size = 0;
    int64_t duration_ms;
    int subsongs;
    int ret;
    const char *hint = s->url && s->url[0] ? s->url : "input.adl";

    ret = read_all_input(s, &buf, &size);
    if (ret < 0) {
        av_log(s, AV_LOG_ERROR, "Reading input buffer failed.\n");
        return ret;
    }

    adplug->decoder = adplug_decoder_open_memory(buf, size, hint,
                                                 adplug->sample_rate,
                                                 adplug->channels,
                                                 adplug->subsong,
                                                 adplug->max_duration_ms);
    av_free(buf);
    if (!adplug->decoder) {
        av_log(s, AV_LOG_ERROR, "AdPlug could not open input as a supported file.\n");
        return AVERROR_INVALIDDATA;
    }

    subsongs = adplug_decoder_subsong_count(adplug->decoder);
    av_dict_set_int(&s->metadata, "subsong", adplug->subsong, 0);
    av_dict_set_int(&s->metadata, "subsong_count", subsongs, 0);
    add_meta(s, "encoder", adplug_decoder_type(adplug->decoder));
    add_meta(s, "title", adplug_decoder_title(adplug->decoder));
    add_meta(s, "artist", adplug_decoder_author(adplug->decoder));
    add_meta(s, "comment", adplug_decoder_description(adplug->decoder));

    st = avformat_new_stream(s, NULL);
    if (!st)
        return AVERROR(ENOMEM);

    st->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    st->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
    st->codecpar->sample_rate = adplug->sample_rate;
    st->codecpar->bits_per_coded_sample = 16;
    st->codecpar->block_align = adplug->channels * 2;
    av_channel_layout_default(&st->codecpar->ch_layout, adplug->channels);
    avpriv_set_pts_info(st, 64, 1, adplug->sample_rate);

    duration_ms = adplug_decoder_duration_ms(adplug->decoder);
    if (duration_ms > 0)
        st->duration = av_rescale(duration_ms, adplug->sample_rate, 1000);

    adplug->next_pts = 0;
    return 0;
}

static int read_packet_adplug(AVFormatContext *s, AVPacket *pkt)
{
    AdPlugContext *adplug = s->priv_data;
    int packet_size = adplug->packet_frames * adplug->channels * 2;
    int frames;
    int ret;

    ret = av_new_packet(pkt, packet_size);
    if (ret < 0)
        return ret;

    frames = adplug_decoder_render(adplug->decoder,
                                   (int16_t *)pkt->data,
                                   adplug->packet_frames);
    if (frames < 0) {
        const char *error = adplug_decoder_last_error(adplug->decoder);
        av_log(s, AV_LOG_ERROR, "AdPlug render failed%s%s\n",
               error && error[0] ? ": " : "",
               error && error[0] ? error : "");
        av_packet_unref(pkt);
        return AVERROR_EXTERNAL;
    }
    if (frames == 0) {
        av_packet_unref(pkt);
        return AVERROR_EOF;
    }

    av_shrink_packet(pkt, frames * adplug->channels * 2);
    pkt->stream_index = 0;
    pkt->pts = pkt->dts = adplug->next_pts;
    pkt->duration = frames;
    adplug->next_pts += frames;
    return 0;
}

static int read_close_adplug(AVFormatContext *s)
{
    AdPlugContext *adplug = s->priv_data;

    adplug_decoder_close(adplug->decoder);
    adplug->decoder = NULL;
    return 0;
}

static int read_seek_adplug(AVFormatContext *s, int stream_idx, int64_t ts, int flags)
{
    return AVERROR(ENOSYS);
}

static const AVClass class_adplug = {
    .class_name = "libadplug",
    .item_name  = av_default_item_name,
    .option     = options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFInputFormat ff_libadplug_demuxer = {
    .p.name         = "libadplug",
    .p.long_name    = NULL_IF_CONFIG_SMALL("AdPlug music formats"),
    .p.priv_class   = &class_adplug,
    .priv_data_size = sizeof(AdPlugContext),
    .flags_internal = FF_INFMT_FLAG_INIT_CLEANUP,
    .read_header    = read_header_adplug,
    .read_packet    = read_packet_adplug,
    .read_close     = read_close_adplug,
    .read_seek      = read_seek_adplug,
};
