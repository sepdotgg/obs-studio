/******************************************************************************
    Copyright (C) 2023 by Lain Bailey <lain@obsproject.com>

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/
#include "ffmpeg-mux/ffmpeg-mux.h"
#include "obs-ffmpeg-mux.h"
#include "obs-ffmpeg-formats.h"

#include <inttypes.h>
#include <time.h>

#ifdef _WIN32
#include "util/windows/win-version.h"
#endif

#include <libavformat/avformat.h>

#define MAXPATH 260

#define do_log(level, format, ...) \
	blog(level, "[ffmpeg muxer: '%s'] " format, obs_output_get_name(stream->output), ##__VA_ARGS__)

#define warn(format, ...) do_log(LOG_WARNING, format, ##__VA_ARGS__)
#define info(format, ...) do_log(LOG_INFO, format, ##__VA_ARGS__)

static const char *ffmpeg_mux_getname(void *type)
{
	UNUSED_PARAMETER(type);
	return obs_module_text("FFmpegMuxer");
}

#ifndef NEW_MPEGTS_OUTPUT
static const char *ffmpeg_mpegts_mux_getname(void *type)
{
	UNUSED_PARAMETER(type);
	return obs_module_text("FFmpegMpegtsMuxer");
}
#endif

static inline void replay_buffer_clear(struct ffmpeg_muxer *stream)
{
	while (stream->packets.size > 0) {
		struct encoder_packet pkt;
		deque_pop_front(&stream->packets, &pkt, sizeof(pkt));
		obs_encoder_packet_release(&pkt);
	}

	deque_free(&stream->packets);

	while (stream->continuous_packets.size > 0) {
		struct encoder_packet pkt;
		deque_pop_front(&stream->continuous_packets, &pkt, sizeof(pkt));
		obs_encoder_packet_release(&pkt);
	}

	deque_free(&stream->continuous_packets);

	stream->cur_size = 0;
	stream->cur_time = 0;
	stream->max_size = 0;
	stream->max_time = 0;
	stream->save_ts = 0;
	stream->keyframes = 0;
	stream->replay_to_rec = false;
	stream->convert_offset_sec = 0;
	stream->replay_to_rec_state = BUFFERING;
}

static void ffmpeg_mux_destroy(void *data)
{
	struct ffmpeg_muxer *stream = data;

	replay_buffer_clear(stream);
	if (stream->mux_thread_joinable)
		pthread_join(stream->mux_thread, NULL);
	for (size_t i = 0; i < stream->mux_packets.num; i++)
		obs_encoder_packet_release(&stream->mux_packets.array[i]);
	da_free(stream->mux_packets);
	deque_free(&stream->packets);

	os_process_pipe_destroy(stream->pipe);
	dstr_free(&stream->path);
	dstr_free(&stream->printable_path);
	dstr_free(&stream->stream_key);
	dstr_free(&stream->muxer_settings);
	bfree(stream);
}

static void split_file_proc(void *data, calldata_t *cd)
{
	struct ffmpeg_muxer *stream = data;

	calldata_set_bool(cd, "split_file_enabled", stream->split_file);
	if (!stream->split_file)
		return;

	os_atomic_set_bool(&stream->manual_split, true);
}

static void *ffmpeg_mux_create(obs_data_t *settings, obs_output_t *output)
{
	struct ffmpeg_muxer *stream = bzalloc(sizeof(*stream));
	stream->output = output;

	if (obs_output_get_flags(output) & OBS_OUTPUT_SERVICE)
		stream->is_network = true;

	signal_handler_t *sh = obs_output_get_signal_handler(output);
	signal_handler_add(sh, "void file_changed(string next_file)");

	proc_handler_t *ph = obs_output_get_proc_handler(output);
	proc_handler_add(ph, "void split_file(out bool split_file_enabled)", split_file_proc, stream);

	UNUSED_PARAMETER(settings);
	return stream;
}

#ifdef _WIN32
#define FFMPEG_MUX "obs-ffmpeg-mux.exe"
#else
#define FFMPEG_MUX "obs-ffmpeg-mux"
#endif

#ifndef _WIN32
#include <sys/stat.h>
static char *find_executable_in_path(const char *name)
{
	const char *path_env = getenv("PATH");
	if (!path_env || !name)
		return NULL;

	char *path_copy = bstrdup(path_env);
	char *saveptr = NULL;
	char *dir = strtok_r(path_copy, ":", &saveptr);

	while (dir) {
		struct dstr full_path = {0};
		dstr_printf(&full_path, "%s/%s", dir, name);

		struct stat st;
		if (stat(full_path.array, &st) == 0 && (st.st_mode & S_IXUSR)) {
			bfree(path_copy);
			return full_path.array;
		}

		dstr_free(&full_path);
		dir = strtok_r(NULL, ":", &saveptr);
	}

	bfree(path_copy);
	return NULL;
}
#endif

static inline bool capturing(struct ffmpeg_muxer *stream)
{
	return os_atomic_load_bool(&stream->capturing);
}

bool stopping(struct ffmpeg_muxer *stream)
{
	return os_atomic_load_bool(&stream->stopping);
}

bool active(struct ffmpeg_muxer *stream)
{
	return os_atomic_load_bool(&stream->active);
}

static void add_video_encoder_params(struct ffmpeg_muxer *stream, os_process_args_t *args, obs_encoder_t *vencoder)
{
	obs_data_t *settings = obs_encoder_get_settings(vencoder);
	int bitrate = (int)obs_data_get_int(settings, "bitrate");
	video_t *video = obs_get_video();
	const struct video_output_info *info = video_output_get_info(video);

	int codec_tag = (int)obs_data_get_int(settings, "codec_type");
#if __BYTE_ORDER == __LITTLE_ENDIAN
	codec_tag = ((codec_tag >> 24) & 0x000000FF) | ((codec_tag << 8) & 0x00FF0000) |
		    ((codec_tag >> 8) & 0x0000FF00) | ((codec_tag << 24) & 0xFF000000);
#endif

	obs_data_release(settings);

	enum AVColorPrimaries pri = AVCOL_PRI_UNSPECIFIED;
	enum AVColorTransferCharacteristic trc = AVCOL_TRC_UNSPECIFIED;
	enum AVColorSpace spc = AVCOL_SPC_UNSPECIFIED;
	switch (info->colorspace) {
	case VIDEO_CS_601:
		pri = AVCOL_PRI_SMPTE170M;
		trc = AVCOL_TRC_SMPTE170M;
		spc = AVCOL_SPC_SMPTE170M;
		break;
	case VIDEO_CS_DEFAULT:
	case VIDEO_CS_709:
		pri = AVCOL_PRI_BT709;
		trc = AVCOL_TRC_BT709;
		spc = AVCOL_SPC_BT709;
		break;
	case VIDEO_CS_SRGB:
		pri = AVCOL_PRI_BT709;
		trc = AVCOL_TRC_IEC61966_2_1;
		spc = AVCOL_SPC_BT709;
		break;
	case VIDEO_CS_2100_PQ:
		pri = AVCOL_PRI_BT2020;
		trc = AVCOL_TRC_SMPTE2084;
		spc = AVCOL_SPC_BT2020_NCL;
		break;
	case VIDEO_CS_2100_HLG:
		pri = AVCOL_PRI_BT2020;
		trc = AVCOL_TRC_ARIB_STD_B67;
		spc = AVCOL_SPC_BT2020_NCL;
	}

	const enum AVColorRange range = (info->range == VIDEO_RANGE_FULL) ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
	const enum AVChromaLocation chroma_location =
		determine_chroma_location(obs_to_ffmpeg_video_format(info->format), spc);

	const int max_luminance = (trc == AVCOL_TRC_SMPTE2084) ? (int)obs_get_video_hdr_nominal_peak_level()
							       : ((trc == AVCOL_TRC_ARIB_STD_B67) ? 1000 : 0);

	os_process_args_add_arg(args, obs_encoder_get_codec(vencoder));
	os_process_args_add_argf(args, "%d", bitrate);
	os_process_args_add_argf(args, "%d", obs_output_get_width(stream->output));
	os_process_args_add_argf(args, "%d", obs_output_get_height(stream->output));
	os_process_args_add_argf(args, "%d", (int)pri);
	os_process_args_add_argf(args, "%d", (int)trc);
	os_process_args_add_argf(args, "%d", (int)spc);
	os_process_args_add_argf(args, "%d", (int)range);
	os_process_args_add_argf(args, "%d", (int)chroma_location);
	os_process_args_add_argf(args, "%d", max_luminance);
	os_process_args_add_argf(args, "%d", (int)info->fps_num);
	os_process_args_add_argf(args, "%d", (int)info->fps_den);
	os_process_args_add_argf(args, "%d", codec_tag);
}

static void add_audio_encoder_params(os_process_args_t *args, obs_encoder_t *aencoder)
{
	obs_data_t *settings = obs_encoder_get_settings(aencoder);
	int bitrate = (int)obs_data_get_int(settings, "bitrate");
	audio_t *audio = obs_get_audio();

	obs_data_release(settings);

	os_process_args_add_arg(args, obs_encoder_get_name(aencoder));
	os_process_args_add_argf(args, "%d", bitrate);
	os_process_args_add_argf(args, "%d", (int)obs_encoder_get_sample_rate(aencoder));
	os_process_args_add_argf(args, "%d", (int)obs_encoder_get_frame_size(aencoder));
	os_process_args_add_argf(args, "%d", (int)obs_encoder_get_priming_samples(aencoder));
	os_process_args_add_argf(args, "%d", (int)audio_output_get_channels(audio));
}

static void log_muxer_params(struct ffmpeg_muxer *stream, const char *settings)
{
	int ret;

	AVDictionary *dict = NULL;
	if ((ret = av_dict_parse_string(&dict, settings, "=", " ", 0))) {
		warn("Failed to parse muxer settings: %s\n%s", av_err2str(ret), settings);

		av_dict_free(&dict);
		return;
	}

	if (av_dict_count(dict) > 0) {
		struct dstr str = {0};

		AVDictionaryEntry *entry = NULL;
		while ((entry = av_dict_get(dict, "", entry, AV_DICT_IGNORE_SUFFIX)))
			dstr_catf(&str, "\n\t%s=%s", entry->key, entry->value);

		info("Using muxer settings:%s", str.array);
		dstr_free(&str);
	}

	av_dict_free(&dict);
}

static void add_stream_key(os_process_args_t *args, struct ffmpeg_muxer *stream)
{
	os_process_args_add_arg(args, dstr_is_empty(&stream->stream_key) ? "" : stream->stream_key.array);
}

static void add_muxer_params(os_process_args_t *args, struct ffmpeg_muxer *stream)
{
	struct dstr mux = {0};

	if (dstr_is_empty(&stream->muxer_settings)) {
		obs_data_t *settings = obs_output_get_settings(stream->output);
		dstr_copy(&mux, obs_data_get_string(settings, "muxer_settings"));
		obs_data_release(settings);
	} else {
		dstr_copy(&mux, stream->muxer_settings.array);
	}

	log_muxer_params(stream, mux.array);
	os_process_args_add_arg(args, mux.array ? mux.array : "");

	dstr_free(&mux);
}

static void build_command_line(struct ffmpeg_muxer *stream, os_process_args_t **args, const char *path)
{
	obs_encoder_t *vencoder = obs_output_get_video_encoder(stream->output);
	obs_encoder_t *aencoders[MAX_AUDIO_MIXES];
	int num_tracks = 0;

	for (;;) {
		obs_encoder_t *aencoder = obs_output_get_audio_encoder(stream->output, num_tracks);
		if (!aencoder)
			break;

		aencoders[num_tracks] = aencoder;
		num_tracks++;
	}

	char *exe = os_get_executable_path_ptr(FFMPEG_MUX);

  if (os_file_exists(exe)) {
    *args = os_process_args_create(exe);
	} else {
    blog(LOG_INFO, "Did not find FFMPEG_MUX exe, fallback to PATH search");

#ifndef _WIN32
    char *path_exe = find_executable_in_path(FFMPEG_MUX);
    if (path_exe) {
      blog(LOG_INFO, "Found FFMPEG_MUX in PATH: %s", path_exe);
      *args = os_process_args_create(path_exe);
      bfree(path_exe);
    } else {
      blog(LOG_WARNING, "Could not find %s in PATH", FFMPEG_MUX);
      *args = os_process_args_create(FFMPEG_MUX);
    }
#else
    *args = os_process_args_create(FFMPEG_MUX);
#endif
  }

  bfree(exe);

	dstr_copy(&stream->path, path);
	os_process_args_add_arg(*args, path);
	os_process_args_add_argf(*args, "%d", vencoder ? 1 : 0);
	os_process_args_add_argf(*args, "%d", num_tracks);

	if (vencoder)
		add_video_encoder_params(stream, *args, vencoder);

	if (num_tracks) {
		os_process_args_add_arg(*args, obs_encoder_get_codec(aencoders[0]));

		for (int i = 0; i < num_tracks; i++) {
			add_audio_encoder_params(*args, aencoders[i]);
		}
	}

	add_stream_key(*args, stream);
	add_muxer_params(*args, stream);
}

void start_pipe(struct ffmpeg_muxer *stream, const char *path)
{
	os_process_args_t *args = NULL;
	build_command_line(stream, &args, path);
	stream->pipe = os_process_pipe_create2(args, "w");
	os_process_args_destroy(args);
}

static void set_file_not_readable_error(struct ffmpeg_muxer *stream, obs_data_t *settings, const char *path)
{
	struct dstr error_message;
	dstr_init_copy(&error_message, obs_module_text("UnableToWritePath"));
#ifdef _WIN32
	/* special warning for Windows 10 users about Defender */
	struct win_version_info ver;
	get_win_ver(&ver);
	if (ver.major >= 10) {
		dstr_cat(&error_message, "\n\n");
		dstr_cat(&error_message, obs_module_text("WarnWindowsDefender"));
	}
#endif
	dstr_replace(&error_message, "%1", path);
	obs_output_set_last_error(stream->output, error_message.array);
	dstr_free(&error_message);
	obs_data_release(settings);
}

inline static void ts_offset_clear(struct ffmpeg_muxer *stream)
{
	stream->await_keyframe = false;
	stream->found_video = false;
	stream->video_pts_offset = 0;

	for (size_t i = 0; i < MAX_AUDIO_MIXES; i++) {
		stream->found_audio[i] = false;
		stream->audio_dts_offsets[i] = 0;
	}
}

static inline int64_t packet_pts_usec(struct encoder_packet *packet)
{
	return packet->pts * 1000000 / packet->timebase_den;
}

inline static void ts_offset_update(struct ffmpeg_muxer *stream, struct encoder_packet *packet)
{
	if (packet->type == OBS_ENCODER_VIDEO) {
		if (!stream->found_video) {
			stream->video_pts_offset = packet->pts;
			stream->found_video = true;
		}
		return;
	}

	if (stream->found_audio[packet->track_idx])
		return;

	stream->audio_dts_offsets[packet->track_idx] = packet->dts;
	stream->found_audio[packet->track_idx] = true;
}

static inline void update_encoder_settings(struct ffmpeg_muxer *stream, const char *path)
{
	obs_encoder_t *vencoder = obs_output_get_video_encoder(stream->output);
	const char *ext = strrchr(path, '.');

	/* if using m3u8, repeat headers */
	if (ext && strcmp(ext, ".m3u8") == 0) {
		obs_data_t *settings = obs_encoder_get_settings(vencoder);
		obs_data_set_bool(settings, "repeat_headers", true);
		obs_encoder_update(vencoder, settings);
		obs_data_release(settings);
	}
}

static inline bool ffmpeg_mux_start_internal(struct ffmpeg_muxer *stream, obs_data_t *settings)
{
	const char *path = obs_data_get_string(settings, "path");

	update_encoder_settings(stream, path);

	if (!obs_output_can_begin_data_capture(stream->output, 0))
		return false;
	if (!obs_output_initialize_encoders(stream->output, 0))
		return false;

	if (stream->is_network) {
		obs_service_t *service;
		service = obs_output_get_service(stream->output);
		if (!service)
			return false;
		path = obs_service_get_connect_info(service, OBS_SERVICE_CONNECT_INFO_SERVER_URL);
		stream->split_file = false;
	} else {

		stream->max_time = obs_data_get_int(settings, "max_time_sec") * 1000000LL;
		stream->max_size = obs_data_get_int(settings, "max_size_mb") * (1024 * 1024);
		stream->split_file = obs_data_get_bool(settings, "split_file");
		stream->allow_overwrite = obs_data_get_bool(settings, "allow_overwrite");
		stream->cur_size = 0;
		stream->sent_headers = false;
	}

	ts_offset_clear(stream);

	if (!stream->is_network) {
		/* ensure output path is writable to avoid generic error
		 * message.
		 *
		 * TODO: remove once ffmpeg-mux is refactored to pass
		 * errors back */
		FILE *test_file = os_fopen(path, "wb");
		if (!test_file) {
			set_file_not_readable_error(stream, settings, path);
			return false;
		}

		fclose(test_file);
		os_unlink(path);
	}

	start_pipe(stream, path);

	if (!stream->pipe) {
		obs_output_set_last_error(stream->output, obs_module_text("HelperProcessFailed"));
		warn("Failed to create process pipe");
		return false;
	}

	/* write headers and start capture */
	os_atomic_set_bool(&stream->active, true);
	os_atomic_set_bool(&stream->capturing, true);
	os_atomic_set_bool(&stream->stopping, false);
	stream->total_bytes = 0;
	obs_output_begin_data_capture(stream->output, 0);

	info("Writing file '%s'...", stream->path.array);
	return true;
}

static bool ffmpeg_mux_start(void *data)
{
	struct ffmpeg_muxer *stream = data;

	obs_data_t *settings = obs_output_get_settings(stream->output);
	bool success = ffmpeg_mux_start_internal(stream, settings);
	obs_data_release(settings);

	return success;
}

int deactivate(struct ffmpeg_muxer *stream, int code)
{
	int ret = -1;

	if (stream->is_hls) {
		if (stream->mux_thread_joinable) {
			os_event_signal(stream->stop_event);
			os_sem_post(stream->write_sem);
			pthread_join(stream->mux_thread, NULL);
			stream->mux_thread_joinable = false;
		}
	}

	if (active(stream)) {
		ret = os_process_pipe_destroy(stream->pipe);
		stream->pipe = NULL;

		os_atomic_set_bool(&stream->active, false);
		os_atomic_set_bool(&stream->sent_headers, false);

		info("Output of file '%s' stopped",
		     dstr_is_empty(&stream->printable_path) ? stream->path.array : stream->printable_path.array);
	}

	if (code) {
		obs_output_signal_stop(stream->output, code);
	} else if (stopping(stream)) {
		obs_output_end_data_capture(stream->output);
	}

	if (stream->is_hls) {
		pthread_mutex_lock(&stream->write_mutex);

		while (stream->packets.size) {
			struct encoder_packet packet;
			deque_pop_front(&stream->packets, &packet, sizeof(packet));
			obs_encoder_packet_release(&packet);
		}

		pthread_mutex_unlock(&stream->write_mutex);
	}

	os_atomic_set_bool(&stream->stopping, false);
	return ret;
}

void ffmpeg_mux_stop(void *data, uint64_t ts)
{
	struct ffmpeg_muxer *stream = data;

	if (capturing(stream) || ts == 0) {
		stream->stop_ts = (int64_t)ts / 1000LL;
		os_atomic_set_bool(&stream->stopping, true);
		os_atomic_set_bool(&stream->capturing, false);
	}
}

static void signal_failure(struct ffmpeg_muxer *stream)
{
	char error[1024];
	int ret;
	int code;

	size_t len;

	len = os_process_pipe_read_err(stream->pipe, (uint8_t *)error, sizeof(error) - 1);

	if (len > 0) {
		error[len] = 0;
		warn("ffmpeg-mux: %s", error);
		obs_output_set_last_error(stream->output, error);
	}

	ret = deactivate(stream, 0);

	switch (ret) {
	case FFM_UNSUPPORTED:
		code = OBS_OUTPUT_UNSUPPORTED;
		break;
	default:
		if (stream->is_network) {
			code = OBS_OUTPUT_DISCONNECTED;
		} else {
			code = OBS_OUTPUT_ENCODE_ERROR;
		}
	}

	obs_output_signal_stop(stream->output, code);
	os_atomic_set_bool(&stream->capturing, false);
}

static void find_best_filename(struct dstr *path, bool space)
{
	int num = 2;

	if (!os_file_exists(path->array))
		return;

	const char *ext = strrchr(path->array, '.');
	if (!ext)
		return;

	size_t extstart = ext - path->array;
	struct dstr testpath;
	dstr_init_copy_dstr(&testpath, path);
	for (;;) {
		dstr_resize(&testpath, extstart);
		dstr_catf(&testpath, space ? " (%d)" : "_%d", num++);
		dstr_cat(&testpath, ext);

		if (!os_file_exists(testpath.array)) {
			dstr_free(path);
			dstr_init_move(path, &testpath);
			break;
		}
	}
}

static void generate_filename(struct ffmpeg_muxer *stream, struct dstr *dst, bool overwrite)
{
	obs_data_t *settings = obs_output_get_settings(stream->output);
	const char *dir = obs_data_get_string(settings, "directory");
	const char *fmt = obs_data_get_string(settings, "format");
	const char *ext = obs_data_get_string(settings, "extension");
	bool space = obs_data_get_bool(settings, "allow_spaces");

	char *filename = os_generate_formatted_filename(ext, space, fmt);

	dstr_copy(dst, dir);
	dstr_replace(dst, "\\", "/");
	if (dstr_end(dst) != '/')
		dstr_cat_ch(dst, '/');
	dstr_cat(dst, filename);

	char *slash = strrchr(dst->array, '/');
	if (slash) {
		*slash = 0;
		os_mkdirs(dst->array);
		*slash = '/';
	}

	if (!overwrite)
		find_best_filename(dst, space);

	bfree(filename);
	obs_data_release(settings);
}

bool write_packet(struct ffmpeg_muxer *stream, struct encoder_packet *packet)
{
	bool is_video = packet->type == OBS_ENCODER_VIDEO;
	size_t ret;

	struct ffm_packet_info info = {.pts = packet->pts,
				       .dts = packet->dts,
				       .size = (uint32_t)packet->size,
				       .index = (int)packet->track_idx,
				       .type = is_video ? FFM_PACKET_VIDEO : FFM_PACKET_AUDIO,
				       .keyframe = packet->keyframe};

	if (stream->split_file) {
		if (is_video) {
			info.dts -= stream->video_pts_offset;
			info.pts -= stream->video_pts_offset;
		} else {
			info.dts -= stream->audio_dts_offsets[info.index];
			info.pts -= stream->audio_dts_offsets[info.index];
		}
	}

	ret = os_process_pipe_write(stream->pipe, (const uint8_t *)&info, sizeof(info));
	if (ret != sizeof(info)) {
		warn("os_process_pipe_write for info structure failed");
		signal_failure(stream);
		return false;
	}

	ret = os_process_pipe_write(stream->pipe, packet->data, packet->size);
	if (ret != packet->size) {
		warn("os_process_pipe_write for packet data failed");
		signal_failure(stream);
		return false;
	}

	stream->total_bytes += packet->size;

	if (stream->split_file)
		stream->cur_size += packet->size;

	return true;
}

static bool send_audio_headers(struct ffmpeg_muxer *stream, obs_encoder_t *aencoder, size_t idx)
{
	struct encoder_packet packet = {.type = OBS_ENCODER_AUDIO, .timebase_den = 1, .track_idx = idx};

	if (!obs_encoder_get_extra_data(aencoder, &packet.data, &packet.size))
		return false;
	return write_packet(stream, &packet);
}

static bool send_video_headers(struct ffmpeg_muxer *stream)
{
	obs_encoder_t *vencoder = obs_output_get_video_encoder(stream->output);

	struct encoder_packet packet = {.type = OBS_ENCODER_VIDEO, .timebase_den = 1};

	if (!obs_encoder_get_extra_data(vencoder, &packet.data, &packet.size))
		return false;
	return write_packet(stream, &packet);
}

bool send_headers(struct ffmpeg_muxer *stream)
{
	obs_encoder_t *aencoder;
	size_t idx = 0;

	if (!send_video_headers(stream))
		return false;

	do {
		aencoder = obs_output_get_audio_encoder(stream->output, idx);
		if (aencoder) {
			if (!send_audio_headers(stream, aencoder, idx)) {
				return false;
			}
			idx++;
		}
	} while (aencoder);

	return true;
}

static inline bool should_split(struct ffmpeg_muxer *stream, struct encoder_packet *packet)
{
	/* split at video frame */
	if (packet->type != OBS_ENCODER_VIDEO)
		return false;

	/* don't split group of pictures */
	if (!packet->keyframe)
		return false;

	if (os_atomic_load_bool(&stream->manual_split))
		return true;

	/* reached maximum file size */
	if (stream->max_size > 0 && stream->cur_size + (int64_t)packet->size >= stream->max_size)
		return true;

	/* reached maximum duration */
	if (stream->max_time > 0 && packet->dts_usec - stream->cur_time >= stream->max_time)
		return true;

	return false;
}

static bool send_new_filename(struct ffmpeg_muxer *stream, const char *filename)
{
	size_t ret;
	uint32_t size = (uint32_t)strlen(filename);
	struct ffm_packet_info info = {.type = FFM_PACKET_CHANGE_FILE, .size = size};

	ret = os_process_pipe_write(stream->pipe, (const uint8_t *)&info, sizeof(info));
	if (ret != sizeof(info)) {
		warn("os_process_pipe_write for info structure failed");
		signal_failure(stream);
		return false;
	}

	ret = os_process_pipe_write(stream->pipe, (const uint8_t *)filename, size);
	if (ret != size) {
		warn("os_process_pipe_write for packet data failed");
		signal_failure(stream);
		return false;
	}

	return true;
}

static bool prepare_split_file(struct ffmpeg_muxer *stream, struct encoder_packet *packet)
{
	generate_filename(stream, &stream->path, stream->allow_overwrite);
	info("Changing output file to '%s'", stream->path.array);

	if (!send_new_filename(stream, stream->path.array)) {
		warn("Failed to send new file name");
		return false;
	}

	calldata_t cd = {0};
	signal_handler_t *sh = obs_output_get_signal_handler(stream->output);
	calldata_set_string(&cd, "next_file", stream->path.array);
	signal_handler_signal(sh, "file_changed", &cd);
	calldata_free(&cd);

	if (!send_headers(stream))
		return false;

	stream->cur_size = 0;
	stream->cur_time = packet->dts_usec;
	ts_offset_clear(stream);

	return true;
}

static inline bool has_audio(struct ffmpeg_muxer *stream)
{
	return !!obs_output_get_audio_encoder(stream->output, 0);
}

static void push_back_packet(mux_packets_t *packets, struct encoder_packet *packet)
{
	struct encoder_packet pkt;
	obs_encoder_packet_ref(&pkt, packet);
	da_push_back(*packets, &pkt);
}

static void ffmpeg_mux_data(void *data, struct encoder_packet *packet)
{
	struct ffmpeg_muxer *stream = data;

	if (!active(stream))
		return;

	/* encoder failure */
	if (!packet) {
		deactivate(stream, OBS_OUTPUT_ENCODE_ERROR);
		return;
	}

	if (stream->split_file && stream->mux_packets.num) {
		int64_t pts_usec = packet_pts_usec(packet);
		struct encoder_packet *first_pkt = stream->mux_packets.array;
		int64_t first_pts_usec = packet_pts_usec(first_pkt);

		if (pts_usec >= first_pts_usec) {
			if (packet->type != OBS_ENCODER_AUDIO) {
				push_back_packet(&stream->mux_packets, packet);
				return;
			}

			if (!prepare_split_file(stream, first_pkt))
				return;
			stream->split_file_ready = true;
		}
	} else if (stream->split_file && should_split(stream, packet)) {
		if (has_audio(stream)) {
			push_back_packet(&stream->mux_packets, packet);
			return;
		} else {
			if (!prepare_split_file(stream, packet))
				return;
			stream->split_file_ready = true;
		}
	}

	if (!stream->sent_headers) {
		if (!send_headers(stream))
			return;

		stream->sent_headers = true;

		if (stream->split_file)
			stream->cur_time = packet->dts_usec;
	}

	if (stopping(stream)) {
		if (packet->sys_dts_usec >= stream->stop_ts) {
			deactivate(stream, 0);
			return;
		}
	}

	if (stream->split_file && stream->split_file_ready) {
		for (size_t i = 0; i < stream->mux_packets.num; i++) {
			struct encoder_packet *pkt = &stream->mux_packets.array[i];
			ts_offset_update(stream, pkt);
			write_packet(stream, pkt);
			obs_encoder_packet_release(pkt);
		}
		da_free(stream->mux_packets);
		stream->split_file_ready = false;
		os_atomic_set_bool(&stream->manual_split, false);
	}

	if (stream->split_file)
		ts_offset_update(stream, packet);

	write_packet(stream, packet);
}

static obs_properties_t *ffmpeg_mux_properties(void *unused)
{
	UNUSED_PARAMETER(unused);

	obs_properties_t *props = obs_properties_create();

	obs_properties_add_text(props, "path", obs_module_text("FilePath"), OBS_TEXT_DEFAULT);
	return props;
}

uint64_t ffmpeg_mux_total_bytes(void *data)
{
	struct ffmpeg_muxer *stream = data;
	return stream->total_bytes;
}

struct obs_output_info ffmpeg_muxer = {
	.id = "ffmpeg_muxer",
	.flags = OBS_OUTPUT_AV | OBS_OUTPUT_ENCODED | OBS_OUTPUT_MULTI_TRACK | OBS_OUTPUT_CAN_PAUSE,
	.get_name = ffmpeg_mux_getname,
	.create = ffmpeg_mux_create,
	.destroy = ffmpeg_mux_destroy,
	.start = ffmpeg_mux_start,
	.stop = ffmpeg_mux_stop,
	.encoded_packet = ffmpeg_mux_data,
	.get_total_bytes = ffmpeg_mux_total_bytes,
	.get_properties = ffmpeg_mux_properties,
};

static int connect_time(struct ffmpeg_muxer *stream)
{
	UNUSED_PARAMETER(stream);
	/* TODO */
	return 0;
}

#ifndef NEW_MPEGTS_OUTPUT
static int ffmpeg_mpegts_mux_connect_time(void *data)
{
	struct ffmpeg_muxer *stream = data;
	/* TODO */
	return connect_time(stream);
}

struct obs_output_info ffmpeg_mpegts_muxer = {
	.id = "ffmpeg_mpegts_muxer",
	.flags = OBS_OUTPUT_AV | OBS_OUTPUT_ENCODED | OBS_OUTPUT_MULTI_TRACK | OBS_OUTPUT_SERVICE,
	.protocols = "SRT;RIST",
	.encoded_video_codecs = "h264",
	.encoded_audio_codecs = "aac;opus",
	.get_name = ffmpeg_mpegts_mux_getname,
	.create = ffmpeg_mux_create,
	.destroy = ffmpeg_mux_destroy,
	.start = ffmpeg_mux_start,
	.stop = ffmpeg_mux_stop,
	.encoded_packet = ffmpeg_mux_data,
	.get_total_bytes = ffmpeg_mux_total_bytes,
	.get_properties = ffmpeg_mux_properties,
	.get_connect_time_ms = ffmpeg_mpegts_mux_connect_time,
};
#endif
/* ------------------------------------------------------------------------ */

static const char *replay_buffer_getname(void *type)
{
	UNUSED_PARAMETER(type);
	return obs_module_text("ReplayBuffer");
}

static void replay_buffer_hotkey(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);

	if (!pressed)
		return;

	struct ffmpeg_muxer *stream = data;

	if (os_atomic_load_bool(&stream->active)) {
		obs_encoder_t *vencoder = obs_output_get_video_encoder(stream->output);
		if (obs_encoder_paused(vencoder)) {
			info("Could not save buffer because encoders paused");
			return;
		}

		stream->save_ts = os_gettime_ns() / 1000LL;
	}
}

static void save_replay_proc(void *data, calldata_t *cd)
{
	replay_buffer_hotkey(data, 0, NULL, true);
	UNUSED_PARAMETER(cd);
}

/* converts a replay buffer into a recording to disk */
static void convert_replay_to_recording_with_offset_proc(void *data, calldata_t *cd)
{
	struct ffmpeg_muxer *stream = data;

	if (stream->replay_to_rec_state != BUFFERING) {
		warn("Cannot convert replay buffer while not in BUFFERING state");
		return;
	}

	os_atomic_set_bool(&stream->stop_recording_requested, false);

	int offset_seconds = (int)calldata_int(cd, "offset_seconds");
	info("Converting replay to recording with offset_seconds: %d", offset_seconds);

	stream->replay_to_rec = true;
	stream->convert_offset_sec = offset_seconds;
	save_replay_proc(data, cd);

	/* save_ts is wall-clock, but the trigger compares it to the encoder's
	   media DTS, which advances per encoded frame and stalls under load.
	   Fire the convert on the next buffered packet. */
	if (stream->save_ts)
		stream->save_ts = 1;
}

static void get_last_replay(void *data, calldata_t *cd)
{
	struct ffmpeg_muxer *stream = data;
	if (!os_atomic_load_bool(&stream->muxing))
		calldata_set_string(cd, "path", stream->path.array);
}

static void stop_recording_proc(void *data, calldata_t *cd);

static void *replay_buffer_create(obs_data_t *settings, obs_output_t *output)
{
	UNUSED_PARAMETER(settings);
	struct ffmpeg_muxer *stream = bzalloc(sizeof(*stream));
	stream->output = output;

	stream->hotkey = obs_hotkey_register_output(output, "ReplayBuffer.Save", obs_module_text("ReplayBuffer.Save"),
						    replay_buffer_hotkey, stream);

	proc_handler_t *ph = obs_output_get_proc_handler(output);
	proc_handler_add(ph, "void save()", save_replay_proc, stream);
	proc_handler_add(ph, "void convert(int offset_seconds)", convert_replay_to_recording_with_offset_proc, stream);
	proc_handler_add(ph, "void get_last_replay(out string path)", get_last_replay, stream);
	proc_handler_add(ph, "void stop_recording()", stop_recording_proc, stream);

	signal_handler_t *sh = obs_output_get_signal_handler(output);
	signal_handler_add(sh, "void saved()");
	signal_handler_add(sh, "void recording_started(string path, int code, int first_frame_wall_ns)");
	signal_handler_add(sh, "void recording_stopped(string path, int last_frame_wall_ns)");

	return stream;
}

static void replay_buffer_destroy(void *data)
{
	struct ffmpeg_muxer *stream = data;
	if (stream->hotkey)
		obs_hotkey_unregister(stream->hotkey);
	ffmpeg_mux_destroy(data);
}

static bool replay_buffer_start(void *data)
{
	struct ffmpeg_muxer *stream = data;

	if (!obs_output_can_begin_data_capture(stream->output, 0))
		return false;
	if (!obs_output_initialize_encoders(stream->output, 0))
		return false;

	obs_data_t *s = obs_output_get_settings(stream->output);
	stream->max_time = obs_data_get_int(s, "max_time_sec") * 1000000LL;
	stream->max_size = obs_data_get_int(s, "max_size_mb") * (1024 * 1024);
	stream->convert_offset_sec = (int)obs_data_get_int(s, "convert_offset_sec");
	obs_data_release(s);

	stream->replay_to_rec_state = BUFFERING;
	os_atomic_set_bool(&stream->active, true);
	os_atomic_set_bool(&stream->capturing, true);
	stream->total_bytes = 0;
	if (!obs_output_begin_data_capture(stream->output, 0)) {
		os_atomic_set_bool(&stream->active, false);
		os_atomic_set_bool(&stream->capturing, false);
		return false;
	}

	return true;
}

static bool purge_front(struct ffmpeg_muxer *stream)
{
	struct encoder_packet pkt;
	bool keyframe;

	if (!stream->packets.size)
		return false;

	deque_pop_front(&stream->packets, &pkt, sizeof(pkt));

	keyframe = pkt.type == OBS_ENCODER_VIDEO && pkt.keyframe;

	if (keyframe)
		stream->keyframes--;

	if (!stream->packets.size) {
		stream->cur_size = 0;
		stream->cur_time = 0;
	} else {
		struct encoder_packet first;
		deque_peek_front(&stream->packets, &first, sizeof(first));
		stream->cur_time = first.dts_usec;
		stream->cur_size -= (int64_t)pkt.size;
	}

	obs_encoder_packet_release(&pkt);
	return keyframe;
}

static inline void purge(struct ffmpeg_muxer *stream)
{
	if (purge_front(stream)) {
		struct encoder_packet pkt;

		for (;;) {
			if (!stream->packets.size)
				return;
			deque_peek_front(&stream->packets, &pkt, sizeof(pkt));
			if (pkt.type == OBS_ENCODER_VIDEO && pkt.keyframe)
				return;

			purge_front(stream);
		}
	}
}

static inline void replay_buffer_purge(struct ffmpeg_muxer *stream, struct encoder_packet *pkt)
{
	if (stream->max_size) {
		if (!stream->packets.size || stream->keyframes <= 2)
			return;
		// queue drained purge and stop before hitting an infinite loop
		while ((stream->cur_size + (int64_t)pkt->size) > stream->max_size) {
			if (!stream->packets.size || stream->keyframes <= 2)
				return;
			purge(stream);
		}
	}

	if (!stream->packets.size || stream->keyframes <= 2)
		return;

	// queue drained purge and stop before hitting an infinite loop
	while ((pkt->dts_usec - stream->cur_time) > stream->max_time) {
		if (!stream->packets.size || stream->keyframes <= 2)
			return;
		purge(stream);
	}
}

static void insert_packet(mux_packets_t *packets, struct encoder_packet *packet, int64_t video_offset,
			  int64_t *audio_offsets, int64_t video_pts_offset, int64_t *audio_dts_offsets)
{
	struct encoder_packet pkt;
	size_t idx;

	obs_encoder_packet_ref(&pkt, packet);

	if (pkt.type == OBS_ENCODER_VIDEO) {
		pkt.dts_usec -= video_offset;
		pkt.dts -= video_pts_offset;
		pkt.pts -= video_pts_offset;
	} else {
		pkt.dts_usec -= audio_offsets[pkt.track_idx];
		pkt.dts -= audio_dts_offsets[pkt.track_idx];
		pkt.pts -= audio_dts_offsets[pkt.track_idx];
	}

	for (idx = packets->num; idx > 0; idx--) {
		struct encoder_packet *p = packets->array + (idx - 1);
		if (p->dts_usec < pkt.dts_usec)
			break;
	}

	da_insert(*packets, idx, &pkt);
}

static void *replay_buffer_mux_thread(void *data)
{
	struct ffmpeg_muxer *stream = data;
	bool error = false;

	start_pipe(stream, stream->path.array);

	if (!stream->pipe) {
		warn("Failed to create process pipe");
		error = true;
		goto error;
	}

	if (!send_headers(stream)) {
		warn("Could not write headers for file '%s'", stream->path.array);
		error = true;
		goto error;
	}

	for (size_t i = 0; i < stream->mux_packets.num; i++) {
		struct encoder_packet *pkt = &stream->mux_packets.array[i];
		if (!write_packet(stream, pkt)) {
			warn("Could not write packet for file '%s'", stream->path.array);
			error = true;
			goto error;
		}
		obs_encoder_packet_release(pkt);
	}

	info("Wrote replay buffer to '%s'", stream->path.array);

error:
	os_process_pipe_destroy(stream->pipe);
	stream->pipe = NULL;
	if (error) {
		for (size_t i = 0; i < stream->mux_packets.num; i++)
			obs_encoder_packet_release(&stream->mux_packets.array[i]);
	}
	da_free(stream->mux_packets);
	os_atomic_set_bool(&stream->muxing, false);

	if (!error) {
		calldata_t cd = {0};
		signal_handler_t *sh = obs_output_get_signal_handler(stream->output);
		signal_handler_signal(sh, "saved", &cd);
	}

	return NULL;
}

/* Encoder timestamps are on the os_gettime_ns monotonic clock, which means
   nothing on its own. Pin it to the wall clock once per recording, because
   re-sampling per frame lets a clock step land between the first and last frame
   and stretch the span. */
static void sample_wall_mono_offset(struct ffmpeg_muxer *stream)
{
	struct timespec ts;
	if (timespec_get(&ts, TIME_UTC) != TIME_UTC) {
		warn("No UTC clock available, cannot timestamp the recording");
		stream->wall_mono_offset_ns = 0;
		return;
	}

	int64_t wall_ns = (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
	stream->wall_mono_offset_ns = wall_ns - (int64_t)os_gettime_ns();
}

/* When this frame actually shows up on screen, in wall clock terms. Reads
   sys_dts_usec because obs-output.c rewrites dts_usec to make the output start
   at zero. The pts/dts gap backs out B-frame reorder. */
static int64_t video_packet_wall_ns(struct ffmpeg_muxer *stream, struct encoder_packet *pkt)
{
	if (!stream->wall_mono_offset_ns)
		return 0;

	int64_t mono_usec = pkt->sys_dts_usec;
	if (pkt->timebase_den > 0)
		mono_usec += (pkt->pts - pkt->dts) * 1000000LL / pkt->timebase_den;
	return stream->wall_mono_offset_ns + mono_usec * 1000LL;
}

/* Tracks when the last frame leaves the screen. Max instead of newest, because
   B-frames turn up out of display order. */
static void latch_last_frame(struct ffmpeg_muxer *stream, struct encoder_packet *pkt)
{
	int64_t end_ns = video_packet_wall_ns(stream, pkt);
	if (!end_ns)
		return;

	if (pkt->timebase_den > 0)
		end_ns += (int64_t)pkt->timebase_num * 1000000000LL / pkt->timebase_den;

	if (end_ns > stream->last_frame_wall_ns)
		stream->last_frame_wall_ns = end_ns;
}

/* True while the file still has no keyframe to open on. The keyframe that
   ends the hold also pins first_frame_wall_ns. */
static bool holding_for_keyframe(struct ffmpeg_muxer *stream, struct encoder_packet *pkt)
{
	if (!stream->await_keyframe)
		return false;
	if (pkt->type == OBS_ENCODER_VIDEO && pkt->keyframe) {
		stream->await_keyframe = false;
		stream->first_frame_wall_ns = video_packet_wall_ns(stream, pkt);
		return false;
	}
	return true;
}

/* Streams missing from the convert snapshot latch their offset here. */
static void rebase_packet(struct ffmpeg_muxer *stream, struct encoder_packet *pkt)
{
	if (pkt->type == OBS_ENCODER_VIDEO) {
		latch_last_frame(stream, pkt);
		if (!stream->found_video) {
			stream->video_pts_offset = pkt->pts;
			stream->found_video = true;
		}
		pkt->dts -= stream->video_pts_offset;
		pkt->pts -= stream->video_pts_offset;
	} else {
		if (!stream->found_audio[pkt->track_idx]) {
			stream->audio_dts_offsets[pkt->track_idx] = pkt->dts;
			stream->found_audio[pkt->track_idx] = true;
		}
		pkt->dts -= stream->audio_dts_offsets[pkt->track_idx];
		pkt->pts -= stream->audio_dts_offsets[pkt->track_idx];
	}
}

static void emit_recording_started(struct ffmpeg_muxer *stream, int code)
{
	signal_handler_t *sh = obs_output_get_signal_handler(stream->output);
	calldata_t cd = {0};
	calldata_set_string(&cd, "path", code == 0 ? stream->path.array : "");
	calldata_set_int(&cd, "code", code);
	calldata_set_int(&cd, "first_frame_wall_ns", code == 0 ? stream->first_frame_wall_ns : 0);
	signal_handler_signal(sh, "recording_started", &cd);
	calldata_free(&cd);
}

static void emit_recording_stopped(struct ffmpeg_muxer *stream)
{
	signal_handler_t *sh = obs_output_get_signal_handler(stream->output);
	calldata_t cd = {0};
	calldata_set_string(&cd, "path", stream->path.array);
	calldata_set_int(&cd, "last_frame_wall_ns", stream->last_frame_wall_ns);
	signal_handler_signal(sh, "recording_stopped", &cd);
	calldata_free(&cd);
}

static void replay_buffer_clear_continuous(struct ffmpeg_muxer *stream)
{
	while (stream->continuous_packets.size > 0) {
		struct encoder_packet pkt;
		deque_pop_front(&stream->continuous_packets, &pkt, sizeof(pkt));
		obs_encoder_packet_release(&pkt);
	}
}

static void drain_continuous_packets_to_pipe(struct ffmpeg_muxer *stream)
{
	// Write any extra packets that have appeared in the meantime.
	while (stream->continuous_packets.size > 0) {
		struct encoder_packet pkt;
		deque_pop_front(&stream->continuous_packets, &pkt, sizeof(pkt));

		if (!holding_for_keyframe(stream, &pkt)) {
			rebase_packet(stream, &pkt);
			write_packet(stream, &pkt);
		}
		obs_encoder_packet_release(&pkt);
	}
}

static void replay_buffer_insert(struct ffmpeg_muxer *stream,
				 struct encoder_packet *packet,
				 struct encoder_packet *pkt)
{
	replay_buffer_purge(stream, pkt);

	if (!stream->packets.size)
		stream->cur_time = pkt->dts_usec;

	stream->cur_size += pkt->size;
	deque_push_back(&stream->packets, packet, sizeof(*packet));

	if (packet->type == OBS_ENCODER_VIDEO && packet->keyframe)
		stream->keyframes++;
}

static void stop_recording_proc(void *data, calldata_t *cd)
{
	struct ffmpeg_muxer *stream = data;
	os_atomic_set_bool(&stream->stop_recording_requested, true);
	UNUSED_PARAMETER(cd);
}

static void *replay_to_recording_mux_thread(void *data)
{
	struct ffmpeg_muxer *stream = data;
	bool error = false;

	start_pipe(stream, stream->path.array);

	if (!stream->pipe) {
		warn("Failed to create process pipe: %s", stream->path.array);
		error = true;
		goto error;
	}

	if (!send_headers(stream)) {
		warn("Could not write headers for file '%s'", stream->path.array);
		error = true;
		goto error;
	}

	// Write packets from replay buffer
	for (size_t i = 0; i < stream->mux_packets.num; i++) {
		struct encoder_packet *pkt = &stream->mux_packets.array[i];

		if (!write_packet(stream, pkt)) {
			warn("Could not write packet for file '%s'", stream->path.array);
			error = true;
			goto error;
		}

		obs_encoder_packet_release(pkt);
	}

	da_free(stream->mux_packets);

	// Keep the pipe open for continuous recording
	// The main thread will continue writing via replay_buffer_data()
	os_atomic_set_bool(&stream->muxing, false);
	return NULL;

error:
	os_process_pipe_destroy(stream->pipe);
	stream->pipe = NULL;

	for (size_t i = 0; i < stream->mux_packets.num; i++)
		obs_encoder_packet_release(&stream->mux_packets.array[i]);

	da_free(stream->mux_packets);
	os_atomic_set_bool(&stream->convert_failed, true);
	os_atomic_set_bool(&stream->muxing, false);

	return NULL;
}

static void replay_to_recording_save_with_offset(struct ffmpeg_muxer *stream, int offset_seconds)
{
	const size_t size = sizeof(struct encoder_packet);
	size_t num_packets = stream->packets.size / size;

	if (num_packets == 0) {
		warn("No packets in replay buffer to save");
		emit_recording_started(stream, OBS_OUTPUT_ERROR);
		return;
	}

	sample_wall_mono_offset(stream);
	ts_offset_clear(stream); // crucial else we might have stale offsets from a previous use
	stream->last_frame_wall_ns = 0;

	// Calculate how many packets to skip based on offset from END of buffer
	size_t skip_packets = 0;

  // Get the timestamp of the last packet (end of buffer)
  struct encoder_packet *last_pkt = deque_data(&stream->packets, (num_packets - 1) * size);
  int64_t end_time = last_pkt->dts_usec;

  // Calculate target time as offset BACK from the end
  int64_t target_time = end_time - ((int64_t)offset_seconds * 1000000LL);
  info("end_time %" PRId64 " usec, target_time %" PRId64 " usec (offset back %d seconds)",
      end_time, target_time, offset_seconds);

  /* Last keyframe at or before the target. Snapping forward would eat the
     caller's preroll, starting early just gives us a bit of extra head. */
  size_t best_keyframe_idx = 0;
  size_t earliest_keyframe_idx = 0;
  bool found_keyframe = false;
  bool found_earliest = false;

  for (size_t i = 0; i < num_packets; i++) {
    struct encoder_packet *pkt = deque_data(&stream->packets, i * size);
    bool video = pkt->type == OBS_ENCODER_VIDEO;

    if (!video || !pkt->keyframe)
      continue;

    if (!found_earliest) {
      earliest_keyframe_idx = i;
      found_earliest = true;
    }

    if ((int64_t)pkt->dts_usec <= target_time) {
      best_keyframe_idx = i;
      found_keyframe = true;
    }
  }

  if (!found_keyframe && found_earliest) {
    warn("No keyframe at or before target time, starting from the earliest one");
    best_keyframe_idx = earliest_keyframe_idx;
    found_keyframe = true;
  }

  if (found_keyframe) {
    skip_packets = best_keyframe_idx;
    struct encoder_packet *best_pkt = deque_data(&stream->packets, best_keyframe_idx * size);
    stream->first_frame_wall_ns = video_packet_wall_ns(stream, best_pkt);
    info("Selected keyframe at packet %zu: DTS=%" PRId64 " (%.1f seconds from end), wall clock %" PRId64 " ns",
        best_keyframe_idx, best_pkt->dts_usec,
        (double)(end_time - best_pkt->dts_usec) / 1000000.0,
        stream->first_frame_wall_ns);
  } else {
    warn("No keyframe in buffer, holding the file until the next one");
    skip_packets = num_packets;
    stream->first_frame_wall_ns = 0;
    stream->await_keyframe = true;
  }

	size_t packets_to_save = num_packets - skip_packets;
	da_reserve(stream->mux_packets, packets_to_save);

	/* ---------------------------- */
	/* reorder packets */
	int64_t video_offset = 0;
	int64_t audio_offsets[MAX_AUDIO_MIXES] = {0};

	for (size_t i = skip_packets; i < num_packets; i++) {
		struct encoder_packet *pkt;
		pkt = deque_data(&stream->packets, i * size);

		bool video = pkt->type == OBS_ENCODER_VIDEO;
		bool audio = pkt->type == OBS_ENCODER_AUDIO;

		if (video)
			latch_last_frame(stream, pkt);

		if (video && !stream->found_video) {
			stream->video_pts_offset = pkt->pts;
			video_offset = pkt->dts_usec;
			stream->found_video = true;
		} else if (audio && !stream->found_audio[pkt->track_idx]) {
			stream->audio_dts_offsets[pkt->track_idx] = pkt->dts;
			audio_offsets[pkt->track_idx] = pkt->dts_usec;
			stream->found_audio[pkt->track_idx] = true;
		}

		insert_packet(
			&stream->mux_packets,
			pkt,
			video_offset,
			audio_offsets,
			stream->video_pts_offset,
			stream->audio_dts_offsets
		);
	}

	/* overwrite=false, back-to-back converts within the same second would
	   otherwise generate the same filename and truncate the recording.
	   find_best_filename dedupes with a " (N)" suffix. */
	generate_filename(stream, &stream->path, false);

	info("State is now: CONVERTING");
	stream->replay_to_rec_state = CONVERTING;

	os_atomic_set_bool(&stream->muxing, true);

	stream->mux_thread_joinable =
		pthread_create(&stream->mux_thread, NULL, replay_to_recording_mux_thread, stream) == 0;
	if (!stream->mux_thread_joinable) {
		warn("Failed to create muxer thread");
		os_atomic_set_bool(&stream->muxing, false);
		stream->replay_to_rec_state = BUFFERING;
		emit_recording_started(stream, OBS_OUTPUT_ERROR);
	}
}

static void replay_buffer_save(struct ffmpeg_muxer *stream)
{
	const size_t size = sizeof(struct encoder_packet);
	size_t num_packets = stream->packets.size / size;

	da_reserve(stream->mux_packets, num_packets);

	/* ---------------------------- */
	/* reorder packets */

	bool found_video = false;
	bool found_audio[MAX_AUDIO_MIXES] = {0};
	int64_t video_offset = 0;
	int64_t video_pts_offset = 0;
	int64_t audio_offsets[MAX_AUDIO_MIXES] = {0};
	int64_t audio_dts_offsets[MAX_AUDIO_MIXES] = {0};

	for (size_t i = 0; i < num_packets; i++) {
		struct encoder_packet *pkt;
		pkt = deque_data(&stream->packets, i * size);

		if (pkt->type == OBS_ENCODER_VIDEO) {
			if (!found_video) {
				video_pts_offset = pkt->pts;
				video_offset = video_pts_offset * 1000000 / pkt->timebase_den;
				found_video = true;
			}
		} else {
			if (!found_audio[pkt->track_idx]) {
				found_audio[pkt->track_idx] = true;
				audio_offsets[pkt->track_idx] = pkt->dts_usec;
				audio_dts_offsets[pkt->track_idx] = pkt->dts;
			}
		}

		insert_packet(&stream->mux_packets, pkt, video_offset, audio_offsets, video_pts_offset,
			      audio_dts_offsets);
	}

	generate_filename(stream, &stream->path, true);

	os_atomic_set_bool(&stream->muxing, true);
	stream->mux_thread_joinable = pthread_create(&stream->mux_thread, NULL, replay_buffer_mux_thread, stream) == 0;
	if (!stream->mux_thread_joinable) {
		warn("Failed to create muxer thread");
		os_atomic_set_bool(&stream->muxing, false);
	}
}

static void deactivate_replay_buffer(struct ffmpeg_muxer *stream, int code)
{
	bool had_recording = stream->replay_to_rec_state == WRITING ||
			     stream->replay_to_rec_state == CONVERTING;

	// Wait for any ongoing mux thread to complete
	if (stream->mux_thread_joinable) {
		pthread_join(stream->mux_thread, NULL);
		stream->mux_thread_joinable = false;
	}

	// Close the pipe properly to finalize the MP4 file
	if (stream->pipe) {
		os_process_pipe_destroy(stream->pipe);
		stream->pipe = NULL;
	}

	if (had_recording)
		emit_recording_stopped(stream);

	stream->replay_to_rec = false;
	stream->replay_to_rec_state = BUFFERING;

	if (code) {
		obs_output_signal_stop(stream->output, code);
	} else if (stopping(stream)) {
		obs_output_end_data_capture(stream->output);
	}

	os_atomic_set_bool(&stream->active, false);
	os_atomic_set_bool(&stream->sent_headers, false);
	os_atomic_set_bool(&stream->stopping, false);
	os_atomic_set_bool(&stream->muxing, false);

	replay_buffer_clear(stream);
}

static void replay_buffer_data(void *data, struct encoder_packet *packet)
{
	struct ffmpeg_muxer *stream = data;
	struct encoder_packet pkt;

	if (!active(stream))
		return;

	/* encoder failure */
	if (!packet) {
		deactivate_replay_buffer(stream, OBS_OUTPUT_ENCODE_ERROR);
		return;
	}

	if (stopping(stream)) {
		if (packet->sys_dts_usec >= stream->stop_ts) {
			deactivate_replay_buffer(stream, 0);
			return;
		}
	}

	obs_encoder_packet_ref(&pkt, packet);

	switch (stream->replay_to_rec_state) {
	case BUFFERING:
		// Normal replay buffer behavior
		replay_buffer_purge(stream, &pkt);

		if (!stream->packets.size)
			stream->cur_time = pkt.dts_usec;

		stream->cur_size += pkt.size;

		deque_push_back(&stream->packets, packet, sizeof(*packet));

		if (packet->type == OBS_ENCODER_VIDEO && packet->keyframe)
			stream->keyframes++;

		// Check for save trigger
		if (stream->save_ts && packet->sys_dts_usec >= stream->save_ts) {
			if (!os_atomic_load_bool(&stream->muxing)) {
				if (stream->mux_thread_joinable) {
					pthread_join(stream->mux_thread, NULL);
					stream->mux_thread_joinable = false;
				}
				stream->save_ts = 0;

				if (stream->replay_to_rec) {
          info("Converting replay buffer");
					replay_to_recording_save_with_offset(stream, stream->convert_offset_sec);
				} else {
          info("Saving replay buffer");
					replay_buffer_save(stream);
				}
			}
		}
		break;

	case CONVERTING:
		// During replay save, buffer new packets for continuous recording
		deque_push_back(&stream->continuous_packets, packet, sizeof(*packet));

		// Mux thread done, join guarantees it no longer touches the pipe,
		// making the encode thread the sole pipe writer from here on.
		if (!os_atomic_load_bool(&stream->muxing)) {
			if (stream->mux_thread_joinable) {
				pthread_join(stream->mux_thread, NULL);
				stream->mux_thread_joinable = false;
			}

			if (os_atomic_load_bool(&stream->convert_failed)) {
				os_atomic_set_bool(&stream->convert_failed, false);
				replay_buffer_clear_continuous(stream);
				stream->replay_to_rec = false;
				stream->replay_to_rec_state = BUFFERING;
				ts_offset_clear(stream);
				emit_recording_started(stream, OBS_OUTPUT_ERROR);
				break;
			}

			drain_continuous_packets_to_pipe(stream);
			stream->replay_to_rec_state = WRITING;
			if (!stream->await_keyframe)
				emit_recording_started(stream, 0);
		}
		break;

	case WRITING:
		// stop_recording_proc sets this from any thread; consumed here
		// where the encode thread is the sole pipe owner.
		if (os_atomic_load_bool(&stream->stop_recording_requested)) {
			if (stream->pipe) {
				os_process_pipe_destroy(stream->pipe);
				stream->pipe = NULL;
			}
			os_atomic_set_bool(&stream->stop_recording_requested, false);
			stream->replay_to_rec = false;
			stream->replay_to_rec_state = BUFFERING;
			ts_offset_clear(stream);
			emit_recording_stopped(stream);

			// the recording left very old packets here
			// drop them so the next purge doesn't spin trying to drain
			while (stream->packets.size > 0) {
				struct encoder_packet stale;
				deque_pop_front(&stream->packets, &stale,
						sizeof(stale));
				obs_encoder_packet_release(&stale);
			}
			stream->cur_size = 0;
			stream->cur_time = 0;
			stream->keyframes = 0;

			replay_buffer_insert(stream, packet, &pkt);
			break;
		}

		// Direct write to continuous recording file
		if (!stream->pipe) {
			warn("failed to get pipe");
			deactivate_replay_buffer(stream, OBS_OUTPUT_ENCODE_ERROR);
			return;
		}

		bool was_holding = stream->await_keyframe;
		if (holding_for_keyframe(stream, &pkt)) {
			obs_encoder_packet_release(&pkt);
			break;
		}
		if (was_holding)
			emit_recording_started(stream, 0);

		rebase_packet(stream, &pkt);
		if (!write_packet(stream, &pkt)) {
			warn("Failed to write packet during continuous recording");
			obs_encoder_packet_release(&pkt);
			deactivate_replay_buffer(stream, OBS_OUTPUT_ENCODE_ERROR);
			return;
		}

		obs_encoder_packet_release(&pkt);
		break;
	}
}

static void replay_buffer_defaults(obs_data_t *s)
{
	obs_data_set_default_int(s, "max_time_sec", 15);
	obs_data_set_default_int(s, "max_size_mb", 500);
	obs_data_set_default_int(s, "convert_offset_sec", 0);
	obs_data_set_default_string(s, "format", "%CCYY-%MM-%DD %hh-%mm-%ss");
	obs_data_set_default_string(s, "extension", "mp4");
	obs_data_set_default_bool(s, "allow_spaces", true);
	obs_data_set_default_bool(s, "replay_to_rec", false);
}

struct obs_output_info replay_buffer = {
	.id = "replay_buffer",
	.flags = OBS_OUTPUT_AV | OBS_OUTPUT_ENCODED | OBS_OUTPUT_MULTI_TRACK | OBS_OUTPUT_CAN_PAUSE,
	.get_name = replay_buffer_getname,
	.create = replay_buffer_create,
	.destroy = replay_buffer_destroy,
	.start = replay_buffer_start,
	.stop = ffmpeg_mux_stop,
	.encoded_packet = replay_buffer_data,
	.get_total_bytes = ffmpeg_mux_total_bytes,
	.get_defaults = replay_buffer_defaults,
};
