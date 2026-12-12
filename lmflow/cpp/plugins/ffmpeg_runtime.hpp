// ffmpeg_runtime.hpp — runtime-loaded FFmpeg API for Python kernel plugins.
//
// The plugins are compiled against FFmpeg 7.x headers but intentionally have no
// link-time FFmpeg dependency. Missing or incompatible system libraries become a
// normal plugin-registration error instead of preventing `import lmflow`.
#ifndef LMFLOW_CPP_PLUGINS_FFMPEG_RUNTIME_HPP_
#define LMFLOW_CPP_PLUGINS_FFMPEG_RUNTIME_HPP_

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavdevice/avdevice.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace lmflow::ffmpeg_runtime {

#define LMFLOW_FFMPEG_RUNTIME_DECLARE(name) inline decltype(&::name) name = nullptr;

LMFLOW_FFMPEG_RUNTIME_DECLARE(av_channel_layout_copy)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_channel_layout_compare)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_channel_layout_default)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_channel_layout_uninit)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_dict_free)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_frame_alloc)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_frame_free)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_frame_get_buffer)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_frame_make_writable)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_free)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_freep)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_get_bytes_per_sample)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_malloc)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_opt_set)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_packet_alloc)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_packet_free)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_packet_rescale_ts)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_packet_unref)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_rescale_q)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_rescale_q_rnd)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_rescale_rnd)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_sample_fmt_is_planar)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_samples_set_silence)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_strerror)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avio_alloc_context)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avio_context_free)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avio_flush)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avutil_version)

LMFLOW_FFMPEG_RUNTIME_DECLARE(avcodec_alloc_context3)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avcodec_find_decoder)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avcodec_find_encoder)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avcodec_find_encoder_by_name)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avcodec_free_context)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avcodec_open2)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avcodec_parameters_copy)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avcodec_parameters_from_context)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avcodec_parameters_to_context)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avcodec_receive_frame)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avcodec_receive_packet)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avcodec_send_frame)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avcodec_send_packet)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avcodec_version)
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avcodec_get_supported_config)
#endif

LMFLOW_FFMPEG_RUNTIME_DECLARE(av_find_best_stream)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_find_input_format)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_interleaved_write_frame)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_read_frame)
LMFLOW_FFMPEG_RUNTIME_DECLARE(av_write_trailer)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avformat_alloc_context)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avformat_alloc_output_context2)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avformat_close_input)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avformat_find_stream_info)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avformat_free_context)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avformat_new_stream)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avformat_open_input)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avformat_write_header)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avformat_version)

LMFLOW_FFMPEG_RUNTIME_DECLARE(avdevice_register_all)
LMFLOW_FFMPEG_RUNTIME_DECLARE(avdevice_version)

LMFLOW_FFMPEG_RUNTIME_DECLARE(swr_alloc_set_opts2)
LMFLOW_FFMPEG_RUNTIME_DECLARE(swr_convert)
LMFLOW_FFMPEG_RUNTIME_DECLARE(swr_free)
LMFLOW_FFMPEG_RUNTIME_DECLARE(swr_get_delay)
LMFLOW_FFMPEG_RUNTIME_DECLARE(swr_init)
LMFLOW_FFMPEG_RUNTIME_DECLARE(swresample_version)

LMFLOW_FFMPEG_RUNTIME_DECLARE(sws_freeContext)
LMFLOW_FFMPEG_RUNTIME_DECLARE(sws_getContext)
LMFLOW_FFMPEG_RUNTIME_DECLARE(sws_scale)
LMFLOW_FFMPEG_RUNTIME_DECLARE(swscale_version)

#undef LMFLOW_FFMPEG_RUNTIME_DECLARE

bool Load();
const char* LastError();

}  // namespace lmflow::ffmpeg_runtime

#ifndef LMFLOW_FFMPEG_RUNTIME_NO_ALIASES
#define av_channel_layout_copy lmflow::ffmpeg_runtime::av_channel_layout_copy
#define av_channel_layout_compare \
  lmflow::ffmpeg_runtime::av_channel_layout_compare
#define av_channel_layout_default lmflow::ffmpeg_runtime::av_channel_layout_default
#define av_channel_layout_uninit lmflow::ffmpeg_runtime::av_channel_layout_uninit
#define av_dict_free lmflow::ffmpeg_runtime::av_dict_free
#define av_frame_alloc lmflow::ffmpeg_runtime::av_frame_alloc
#define av_frame_free lmflow::ffmpeg_runtime::av_frame_free
#define av_frame_get_buffer lmflow::ffmpeg_runtime::av_frame_get_buffer
#define av_frame_make_writable lmflow::ffmpeg_runtime::av_frame_make_writable
#define av_free lmflow::ffmpeg_runtime::av_free
#define av_freep lmflow::ffmpeg_runtime::av_freep
#define av_get_bytes_per_sample lmflow::ffmpeg_runtime::av_get_bytes_per_sample
#define av_malloc lmflow::ffmpeg_runtime::av_malloc
#define av_opt_set lmflow::ffmpeg_runtime::av_opt_set
#define av_packet_alloc lmflow::ffmpeg_runtime::av_packet_alloc
#define av_packet_free lmflow::ffmpeg_runtime::av_packet_free
#define av_packet_rescale_ts lmflow::ffmpeg_runtime::av_packet_rescale_ts
#define av_packet_unref lmflow::ffmpeg_runtime::av_packet_unref
#define av_rescale_q lmflow::ffmpeg_runtime::av_rescale_q
#define av_rescale_q_rnd lmflow::ffmpeg_runtime::av_rescale_q_rnd
#define av_rescale_rnd lmflow::ffmpeg_runtime::av_rescale_rnd
#define av_sample_fmt_is_planar lmflow::ffmpeg_runtime::av_sample_fmt_is_planar
#define av_samples_set_silence lmflow::ffmpeg_runtime::av_samples_set_silence
#define av_strerror lmflow::ffmpeg_runtime::av_strerror
#define avio_alloc_context lmflow::ffmpeg_runtime::avio_alloc_context
#define avio_context_free lmflow::ffmpeg_runtime::avio_context_free
#define avio_flush lmflow::ffmpeg_runtime::avio_flush
#define avutil_version lmflow::ffmpeg_runtime::avutil_version

#define avcodec_alloc_context3 lmflow::ffmpeg_runtime::avcodec_alloc_context3
#define avcodec_find_decoder lmflow::ffmpeg_runtime::avcodec_find_decoder
#define avcodec_find_encoder lmflow::ffmpeg_runtime::avcodec_find_encoder
#define avcodec_find_encoder_by_name lmflow::ffmpeg_runtime::avcodec_find_encoder_by_name
#define avcodec_free_context lmflow::ffmpeg_runtime::avcodec_free_context
#define avcodec_open2 lmflow::ffmpeg_runtime::avcodec_open2
#define avcodec_parameters_copy lmflow::ffmpeg_runtime::avcodec_parameters_copy
#define avcodec_parameters_from_context lmflow::ffmpeg_runtime::avcodec_parameters_from_context
#define avcodec_parameters_to_context lmflow::ffmpeg_runtime::avcodec_parameters_to_context
#define avcodec_receive_frame lmflow::ffmpeg_runtime::avcodec_receive_frame
#define avcodec_receive_packet lmflow::ffmpeg_runtime::avcodec_receive_packet
#define avcodec_send_frame lmflow::ffmpeg_runtime::avcodec_send_frame
#define avcodec_send_packet lmflow::ffmpeg_runtime::avcodec_send_packet
#define avcodec_version lmflow::ffmpeg_runtime::avcodec_version
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
#define avcodec_get_supported_config lmflow::ffmpeg_runtime::avcodec_get_supported_config
#endif

#define av_find_best_stream lmflow::ffmpeg_runtime::av_find_best_stream
#define av_find_input_format lmflow::ffmpeg_runtime::av_find_input_format
#define av_interleaved_write_frame lmflow::ffmpeg_runtime::av_interleaved_write_frame
#define av_read_frame lmflow::ffmpeg_runtime::av_read_frame
#define av_write_trailer lmflow::ffmpeg_runtime::av_write_trailer
#define avformat_alloc_context lmflow::ffmpeg_runtime::avformat_alloc_context
#define avformat_alloc_output_context2 lmflow::ffmpeg_runtime::avformat_alloc_output_context2
#define avformat_close_input lmflow::ffmpeg_runtime::avformat_close_input
#define avformat_find_stream_info lmflow::ffmpeg_runtime::avformat_find_stream_info
#define avformat_free_context lmflow::ffmpeg_runtime::avformat_free_context
#define avformat_new_stream lmflow::ffmpeg_runtime::avformat_new_stream
#define avformat_open_input lmflow::ffmpeg_runtime::avformat_open_input
#define avformat_write_header lmflow::ffmpeg_runtime::avformat_write_header
#define avformat_version lmflow::ffmpeg_runtime::avformat_version

#define avdevice_register_all lmflow::ffmpeg_runtime::avdevice_register_all
#define avdevice_version lmflow::ffmpeg_runtime::avdevice_version

#define swr_alloc_set_opts2 lmflow::ffmpeg_runtime::swr_alloc_set_opts2
#define swr_convert lmflow::ffmpeg_runtime::swr_convert
#define swr_free lmflow::ffmpeg_runtime::swr_free
#define swr_get_delay lmflow::ffmpeg_runtime::swr_get_delay
#define swr_init lmflow::ffmpeg_runtime::swr_init
#define swresample_version lmflow::ffmpeg_runtime::swresample_version

#define sws_freeContext lmflow::ffmpeg_runtime::sws_freeContext
#define sws_getContext lmflow::ffmpeg_runtime::sws_getContext
#define sws_scale lmflow::ffmpeg_runtime::sws_scale
#define swscale_version lmflow::ffmpeg_runtime::swscale_version
#endif

#endif  // LMFLOW_CPP_PLUGINS_FFMPEG_RUNTIME_HPP_
