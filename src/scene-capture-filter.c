/*
Sports Replay
Copyright (C) 2026 Systec <systecinformatica@gmail.com> (https://www.systecinformatica.com.ar)

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program. If not, see <https://www.gnu.org/licenses/>
*/

/* "Sports Replay Mixi": replay capture for scenes, and anything else OBS draws
 * on the GPU instead of delivering as frames (game, window, browser...).
 *
 * The filter draws its parent off-screen once per frame, converts it to NV12
 * on the GPU and reads it back; a worker thread feeds the frames to the same
 * capture core the camera filter uses. The parent is kept "showing", so it is
 * recorded even while it is not on air.
 *
 * Drawing by hand rather than through an obs_view with an output attached is
 * deliberate: an active output locks the user out of OBS's video settings,
 * and this filter runs all the time. */

#include <obs-module.h>
#include <plugin-support.h>
#include <util/platform.h>
#include <util/threading.h>

#include "sr-buffer.h"
#include "sr-capture.h"
#include "sr-credit.h"

#define S_FPS "capture_fps" /* owned by the capture core */
#define S_AUDIO_SOURCE "audio_source"
#define S_MAX_HEIGHT "max_height"

#define STAGES 2
#define QUEUE_SLOTS 4
#define DROPS_WORTH_LOGGING 60

/* Audio further than this from the system clock runs on a clock of its own. */
#define FOREIGN_CLOCK_NS 2000000000ULL
/* Drift after which a foreign clock is lined up with ours again. */
#define RESYNC_NS 300000000LL

extern struct obs_source_info sr_capture_info;

/* BT.709, limited range: what the capture core's encoder is set up for. */
static const char *nv12_effect = "uniform float4x4 ViewProj;\n"
				 "uniform texture2d image;\n"
				 "sampler_state smp { Filter = Linear; AddressU = Clamp; AddressV = Clamp; };\n"
				 "struct VertData { float4 pos : POSITION; float2 uv : TEXCOORD0; };\n"
				 "VertData VSDefault(VertData v_in)\n"
				 "{\n"
				 "	VertData v_out;\n"
				 "	v_out.pos = mul(float4(v_in.pos.xyz, 1.0), ViewProj);\n"
				 "	v_out.uv = v_in.uv;\n"
				 "	return v_out;\n"
				 "}\n"
				 "float4 PSLuma(VertData v_in) : TARGET\n"
				 "{\n"
				 "	float3 c = image.Sample(smp, v_in.uv).rgb;\n"
				 "	float y = dot(c, float3(0.182586, 0.614231, 0.062007)) + 0.062745;\n"
				 "	return float4(y, y, y, 1.0);\n"
				 "}\n"
				 "float4 PSChroma(VertData v_in) : TARGET\n"
				 "{\n"
				 "	float3 c = image.Sample(smp, v_in.uv).rgb;\n"
				 "	float u = dot(c, float3(-0.100644, -0.338572, 0.439216)) + 0.501961;\n"
				 "	float v = dot(c, float3(0.439216, -0.398942, -0.040274)) + 0.501961;\n"
				 "	return float4(u, v, 0.0, 1.0);\n"
				 "}\n"
				 "technique Luma { pass {\n"
				 "	vertex_shader = VSDefault(v_in); pixel_shader = PSLuma(v_in);\n"
				 "} }\n"
				 "technique Chroma { pass {\n"
				 "	vertex_shader = VSDefault(v_in); pixel_shader = PSChroma(v_in);\n"
				 "} }\n";

struct nv12_frame {
	uint8_t *data;
	size_t size;
	uint32_t width;
	uint32_t height;
	uint64_t ts;
};

struct sr_scene_capture {
	obs_source_t *self;
	void *core; /* capture core: encoder, safeguards and replay buffer */

	/* guards parent, audio_name, max_height and frame_interval_ns */
	pthread_mutex_t mutex;
	obs_weak_source_t *parent;
	char *audio_name;
	uint32_t max_height; /* 0 = the size of the source */
	uint64_t frame_interval_ns;

	/* source being kept alive off-air; video tick and destroy only */
	obs_weak_source_t *shown;

	/* audio source being listened to; video tick and destroy only */
	obs_weak_source_t *audio;
	char *audio_attached_name;
	float audio_retry;

	/* audio clock; audio callback only */
	int64_t audio_adjust;
	bool audio_adjusted;
	uint64_t audio_last_ts;

	/* graphics; main rendered callback and destroy only */
	gs_effect_t *effect;
	bool effect_failed;
	gs_texrender_t *scene_render;
	gs_texrender_t *luma_render;
	gs_texrender_t *chroma_render;
	gs_stagesurf_t *luma_stage[STAGES];
	gs_stagesurf_t *chroma_stage[STAGES];
	uint64_t stage_ts[STAGES]; /* 0 = nothing staged */
	size_t stage_idx;
	uint32_t width;
	uint32_t height;
	uint64_t last_kept_ts;

	/* frames on their way to the encoder */
	pthread_t thread;
	bool thread_running;
	volatile bool stop;
	os_sem_t *sem;
	pthread_mutex_t queue_mutex;
	struct nv12_frame queue[QUEUE_SLOTS];
	size_t queue_first;
	size_t queue_count;
	uint64_t dropped;
	uint64_t last_drop_log;
};

struct sr_buffer *sr_scene_capture_get_buffer(void *data)
{
	struct sr_scene_capture *c = data;
	return c ? sr_capture_get_buffer(c->core) : NULL;
}

/* ------------------------------------------------------------------ */
/* encoding                                                            */

static void *encode_thread(void *data)
{
	struct sr_scene_capture *c = data;
	os_set_thread_name("sports-replay: scene capture");

	while (os_sem_wait(c->sem) == 0) {
		if (os_atomic_load_bool(&c->stop))
			break;

		/* the slot stays taken while it is encoded, so the graphics
		 * thread never writes to it */
		pthread_mutex_lock(&c->queue_mutex);
		const struct nv12_frame *slot = c->queue_count ? &c->queue[c->queue_first] : NULL;
		pthread_mutex_unlock(&c->queue_mutex);
		if (!slot)
			continue;

		struct obs_source_frame frame = {0};
		frame.data[0] = slot->data;
		frame.data[1] = slot->data + (size_t)slot->width * slot->height;
		frame.linesize[0] = slot->width;
		frame.linesize[1] = slot->width;
		frame.width = slot->width;
		frame.height = slot->height;
		frame.timestamp = slot->ts;
		frame.format = VIDEO_FORMAT_NV12;
		sr_capture_info.filter_video(c->core, &frame);

		pthread_mutex_lock(&c->queue_mutex);
		c->queue_first = (c->queue_first + 1) % QUEUE_SLOTS;
		c->queue_count--;
		pthread_mutex_unlock(&c->queue_mutex);
	}
	return NULL;
}

static void copy_plane(uint8_t *dst, uint32_t row, uint32_t rows, const uint8_t *src, uint32_t linesize)
{
	if (linesize == row) {
		memcpy(dst, src, (size_t)row * rows);
		return;
	}
	for (uint32_t y = 0; y < rows; y++)
		memcpy(dst + (size_t)y * row, src + (size_t)y * linesize, row);
}

/* An encoder that cannot keep up costs replay frames, never OBS's own. A few
 * are always left out while an encoder opens, and not worth a warning. */
static void report_drop(struct sr_scene_capture *c)
{
	if (++c->dropped < DROPS_WORTH_LOGGING)
		return;
	const uint64_t now = os_gettime_ns();
	if (c->last_drop_log && now - c->last_drop_log < 10000000000ULL)
		return;
	c->last_drop_log = now;

	obs_source_t *parent = obs_filter_get_parent(c->self);
	obs_log(LOG_WARNING, "'%s': replay encoder can't keep up, %llu frames left out",
		obs_source_get_name(parent ? parent : c->self), (unsigned long long)c->dropped);
	c->dropped = 0;
}

/* Reads back the frame staged STAGES frames ago and queues it. */
static void collect_stage(struct sr_scene_capture *c, size_t idx)
{
	const uint64_t ts = c->stage_ts[idx];
	if (!ts)
		return;
	c->stage_ts[idx] = 0;

	pthread_mutex_lock(&c->queue_mutex);
	const bool full = c->queue_count == QUEUE_SLOTS;
	struct nv12_frame *slot = &c->queue[(c->queue_first + c->queue_count) % QUEUE_SLOTS];
	pthread_mutex_unlock(&c->queue_mutex);
	if (full) {
		report_drop(c);
		return;
	}

	const size_t luma_size = (size_t)c->width * c->height;
	const size_t size = luma_size + luma_size / 2;
	if (slot->size != size) {
		bfree(slot->data);
		slot->data = bmalloc(size);
		slot->size = size;
	}
	slot->width = c->width;
	slot->height = c->height;
	slot->ts = ts;

	uint8_t *src;
	uint32_t linesize;
	if (!gs_stagesurface_map(c->luma_stage[idx], &src, &linesize))
		return;
	copy_plane(slot->data, c->width, c->height, src, linesize);
	gs_stagesurface_unmap(c->luma_stage[idx]);

	if (!gs_stagesurface_map(c->chroma_stage[idx], &src, &linesize))
		return;
	copy_plane(slot->data + luma_size, c->width, c->height / 2, src, linesize);
	gs_stagesurface_unmap(c->chroma_stage[idx]);

	pthread_mutex_lock(&c->queue_mutex);
	c->queue_count++;
	pthread_mutex_unlock(&c->queue_mutex);
	os_sem_post(c->sem);
}

/* ------------------------------------------------------------------ */
/* drawing                                                             */

static void free_stages(struct sr_scene_capture *c)
{
	for (size_t i = 0; i < STAGES; i++) {
		gs_stagesurface_destroy(c->luma_stage[i]);
		gs_stagesurface_destroy(c->chroma_stage[i]);
		c->luma_stage[i] = NULL;
		c->chroma_stage[i] = NULL;
		c->stage_ts[i] = 0;
	}
}

static bool prepare_graphics(struct sr_scene_capture *c, uint32_t width, uint32_t height)
{
	if (c->effect_failed)
		return false;

	if (!c->effect) {
		char *error = NULL;
		c->effect = gs_effect_create(nv12_effect, "sports-replay-nv12.effect", &error);
		if (!c->effect) {
			obs_log(LOG_ERROR, "scene capture shader failed: %s", error ? error : "unknown error");
			bfree(error);
			c->effect_failed = true;
			return false;
		}
		bfree(error);
		c->scene_render = gs_texrender_create(GS_BGRA, GS_ZS_NONE);
		c->luma_render = gs_texrender_create(GS_R8, GS_ZS_NONE);
		c->chroma_render = gs_texrender_create(GS_R8G8, GS_ZS_NONE);
	}

	if (width != c->width || height != c->height || !c->luma_stage[0]) {
		free_stages(c);
		c->width = width;
		c->height = height;
		for (size_t i = 0; i < STAGES; i++) {
			c->luma_stage[i] = gs_stagesurface_create(width, height, GS_R8);
			c->chroma_stage[i] = gs_stagesurface_create(width / 2, height / 2, GS_R8G8);
		}
	}

	for (size_t i = 0; i < STAGES; i++) {
		if (!c->luma_stage[i] || !c->chroma_stage[i]) {
			free_stages(c);
			return false;
		}
	}
	return true;
}

static bool draw_scene(struct sr_scene_capture *c, obs_source_t *parent, uint32_t cx, uint32_t cy)
{
	gs_texrender_reset(c->scene_render);
	if (!gs_texrender_begin_with_color_space(c->scene_render, cx, cy, GS_CS_SRGB))
		return false;

	struct vec4 black;
	vec4_set(&black, 0.0f, 0.0f, 0.0f, 1.0f);
	gs_clear(GS_CLEAR_COLOR, &black, 0.0f, 0);
	gs_ortho(0.0f, (float)cx, 0.0f, (float)cy, -100.0f, 100.0f);

	gs_blend_state_push();
	gs_reset_blend_state();
	obs_source_video_render(parent);
	gs_blend_state_pop();

	gs_texrender_end(c->scene_render);
	return true;
}

static bool draw_plane(struct sr_scene_capture *c, gs_texrender_t *target, const char *technique, uint32_t cx,
		       uint32_t cy)
{
	gs_texture_t *tex = gs_texrender_get_texture(c->scene_render);
	gs_texrender_reset(target);
	if (!tex || !gs_texrender_begin(target, cx, cy))
		return false;

	gs_ortho(0.0f, (float)cx, 0.0f, (float)cy, -100.0f, 100.0f);
	gs_blend_state_push();
	gs_enable_blending(false);
	gs_effect_set_texture(gs_effect_get_param_by_name(c->effect, "image"), tex);
	while (gs_effect_loop(c->effect, technique))
		gs_draw_sprite(tex, 0, cx, cy);
	gs_blend_state_pop();

	gs_texrender_end(target);
	return true;
}

/* Same slots as the capture core's frame rate limiter, applied before the
 * frame costs anything. */
static bool keep_frame(struct sr_scene_capture *c, uint64_t ts, uint64_t interval)
{
	if (interval && c->last_kept_ts && ts >= c->last_kept_ts && ts - c->last_kept_ts + interval / 4 < interval)
		return false;
	c->last_kept_ts = ts;
	return true;
}

/* Runs on the graphics thread once per frame, after every source ticked. */
static void on_main_rendered(void *data)
{
	struct sr_scene_capture *c = data;

	if (!obs_source_enabled(c->self))
		return;

	pthread_mutex_lock(&c->mutex);
	obs_source_t *parent = obs_weak_source_get_source(c->parent);
	const uint32_t max_height = c->max_height;
	const uint64_t interval = c->frame_interval_ns;
	pthread_mutex_unlock(&c->mutex);
	if (!parent)
		return;

	const uint32_t cx = obs_source_get_width(parent);
	const uint32_t cy = obs_source_get_height(parent);
	const uint64_t ts = obs_get_video_frame_time();

	uint32_t width = cx;
	uint32_t height = cy;
	if (max_height && height > max_height) {
		width = (uint32_t)((uint64_t)cx * max_height / cy);
		height = max_height;
	}
	width &= ~1u;
	height &= ~1u;

	if (width && height && keep_frame(c, ts, interval) && prepare_graphics(c, width, height)) {
		const size_t idx = c->stage_idx;
		c->stage_idx = (idx + 1) % STAGES;
		collect_stage(c, idx);

		const bool prev_linear = gs_set_linear_srgb(false);
		const bool prev_fb = gs_framebuffer_srgb_enabled();
		gs_enable_framebuffer_srgb(false);

		if (draw_scene(c, parent, cx, cy) && draw_plane(c, c->luma_render, "Luma", width, height) &&
		    draw_plane(c, c->chroma_render, "Chroma", width / 2, height / 2)) {
			gs_stage_texture(c->luma_stage[idx], gs_texrender_get_texture(c->luma_render));
			gs_stage_texture(c->chroma_stage[idx], gs_texrender_get_texture(c->chroma_render));
			c->stage_ts[idx] = ts;
		}

		gs_enable_framebuffer_srgb(prev_fb);
		gs_set_linear_srgb(prev_linear);
	}

	obs_source_release(parent);
}

/* ------------------------------------------------------------------ */
/* audio                                                               */

/* Capture callbacks get the timestamps the source itself produced. Video is
 * stamped with the system clock, so audio has to be brought onto it. */
static uint64_t audio_timestamp(struct sr_scene_capture *c, obs_source_t *source, uint64_t ts)
{
	const uint64_t now = os_gettime_ns();
	const uint64_t distance = ts > now ? ts - now : now - ts;

	if (distance < FOREIGN_CLOCK_NS) {
		c->audio_adjusted = false;
	} else {
		const int64_t drift = (int64_t)(now - ts) - c->audio_adjust;
		if (!c->audio_adjusted || drift > RESYNC_NS || drift < -RESYNC_NS)
			c->audio_adjust = (int64_t)(now - ts);
		c->audio_adjusted = true;
		ts += (uint64_t)c->audio_adjust;
	}
	ts += (uint64_t)obs_source_get_sync_offset(source);

	/* the replay buffer starts over when audio goes back in time */
	if (ts < c->audio_last_ts)
		ts = c->audio_last_ts;
	c->audio_last_ts = ts;
	return ts;
}

static void on_audio(void *param, obs_source_t *source, const struct audio_data *data, bool muted)
{
	UNUSED_PARAMETER(muted);
	struct sr_scene_capture *c = param;

	struct obs_audio_data audio = {0};
	for (size_t i = 0; i < MAX_AV_PLANES; i++)
		audio.data[i] = data->data[i];
	audio.frames = data->frames;
	audio.timestamp = audio_timestamp(c, source, data->timestamp);
	sr_capture_info.filter_audio(c->core, &audio);
}

static void detach_audio(struct sr_scene_capture *c)
{
	obs_source_t *source = obs_weak_source_get_source(c->audio);
	if (source) {
		obs_source_remove_audio_capture_callback(source, on_audio, c);
		obs_source_release(source);
	}
	obs_weak_source_release(c->audio);
	c->audio = NULL;
	bfree(c->audio_attached_name);
	c->audio_attached_name = NULL;
}

/* Follows the audio source picked in the settings. It may not exist yet: at
 * startup, sources load in any order. */
static void update_audio(struct sr_scene_capture *c, float seconds)
{
	pthread_mutex_lock(&c->mutex);
	char *name = bstrdup(c->audio_name ? c->audio_name : "");
	pthread_mutex_unlock(&c->mutex);

	const bool expired = c->audio && obs_weak_source_expired(c->audio);
	if (c->audio && (expired || strcmp(name, c->audio_attached_name) != 0)) {
		detach_audio(c);
		c->audio_retry = 0.0f;
	}

	c->audio_retry -= seconds;
	if (!c->audio && *name && c->audio_retry <= 0.0f) {
		c->audio_retry = 1.0f;
		obs_source_t *source = obs_get_source_by_name(name);
		if (source) {
			obs_source_add_audio_capture_callback(source, on_audio, c);
			c->audio = obs_source_get_weak_source(source);
			c->audio_attached_name = bstrdup(name);
			obs_source_release(source);
		}
	}
	bfree(name);
}

/* ------------------------------------------------------------------ */
/* source                                                              */

static void stop_showing(struct sr_scene_capture *c)
{
	/* a source already being destroyed releases its children by itself */
	obs_source_t *source = obs_weak_source_get_source(c->shown);
	if (source) {
		obs_source_dec_showing(source);
		obs_source_release(source);
	}
	obs_weak_source_release(c->shown);
	c->shown = NULL;
}

static void sr_scene_capture_tick(void *data, float seconds)
{
	struct sr_scene_capture *c = data;

	pthread_mutex_lock(&c->mutex);
	obs_source_t *parent = obs_weak_source_get_source(c->parent);
	pthread_mutex_unlock(&c->mutex);

	const bool want = parent && obs_source_enabled(c->self);
	if (c->shown && (!want || !obs_weak_source_references_source(c->shown, parent)))
		stop_showing(c);
	if (want && !c->shown) {
		obs_source_inc_showing(parent);
		c->shown = obs_source_get_weak_source(parent);
	}
	obs_source_release(parent);

	update_audio(c, seconds);
}

static void sr_scene_capture_filter_add(void *data, obs_source_t *source)
{
	struct sr_scene_capture *c = data;
	pthread_mutex_lock(&c->mutex);
	obs_weak_source_release(c->parent);
	c->parent = obs_source_get_weak_source(source);
	pthread_mutex_unlock(&c->mutex);
}

static void sr_scene_capture_filter_remove(void *data, obs_source_t *source)
{
	UNUSED_PARAMETER(source);
	struct sr_scene_capture *c = data;
	pthread_mutex_lock(&c->mutex);
	obs_weak_source_release(c->parent);
	c->parent = NULL;
	pthread_mutex_unlock(&c->mutex);
}

static const char *sr_scene_capture_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("SportsReplayMixi");
}

static void read_settings(struct sr_scene_capture *c, obs_data_t *settings)
{
	const int fps = (int)obs_data_get_int(settings, S_FPS);

	pthread_mutex_lock(&c->mutex);
	bfree(c->audio_name);
	c->audio_name = bstrdup(obs_data_get_string(settings, S_AUDIO_SOURCE));
	c->max_height = (uint32_t)obs_data_get_int(settings, S_MAX_HEIGHT);
	c->frame_interval_ns = fps > 0 ? 1000000000ULL / (uint64_t)fps : 0;
	pthread_mutex_unlock(&c->mutex);
}

static void sr_scene_capture_update(void *data, obs_data_t *settings)
{
	struct sr_scene_capture *c = data;
	read_settings(c, settings);
	sr_capture_info.update(c->core, settings);
}

static void sr_scene_capture_destroy(void *data)
{
	struct sr_scene_capture *c = data;

	/* waits for a callback in progress */
	obs_remove_main_rendered_callback(on_main_rendered, c);
	detach_audio(c);
	stop_showing(c);

	if (c->thread_running) {
		os_atomic_set_bool(&c->stop, true);
		os_sem_post(c->sem);
		pthread_join(c->thread, NULL);
	}
	os_sem_destroy(c->sem);

	obs_enter_graphics();
	free_stages(c);
	gs_texrender_destroy(c->scene_render);
	gs_texrender_destroy(c->luma_render);
	gs_texrender_destroy(c->chroma_render);
	gs_effect_destroy(c->effect);
	obs_leave_graphics();

	for (size_t i = 0; i < QUEUE_SLOTS; i++)
		bfree(c->queue[i].data);

	sr_capture_info.destroy(c->core);
	obs_weak_source_release(c->parent);
	bfree(c->audio_name);
	pthread_mutex_destroy(&c->queue_mutex);
	pthread_mutex_destroy(&c->mutex);
	bfree(c);
}

static void *sr_scene_capture_create(obs_data_t *settings, obs_source_t *source)
{
	struct sr_scene_capture *c = bzalloc(sizeof(struct sr_scene_capture));
	c->self = source;
	pthread_mutex_init(&c->mutex, NULL);
	pthread_mutex_init(&c->queue_mutex, NULL);
	c->core = sr_capture_info.create(settings, source);
	read_settings(c, settings);

	if (os_sem_init(&c->sem, 0) == 0)
		c->thread_running = pthread_create(&c->thread, NULL, encode_thread, c) == 0;
	if (!c->thread_running) {
		obs_log(LOG_ERROR, "could not start the scene capture thread");
		sr_scene_capture_destroy(c);
		return NULL;
	}

	obs_add_main_rendered_callback(on_main_rendered, c);
	return c;
}

static void sr_scene_capture_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);
	struct sr_scene_capture *c = data;
	obs_source_skip_video_filter(c->self);
}

/* The filter passes the picture through, so it must not change its colors. */
static enum gs_color_space sr_scene_capture_color_space(void *data, size_t count,
							const enum gs_color_space *preferred_spaces)
{
	struct sr_scene_capture *c = data;
	obs_source_t *target = obs_filter_get_target(c->self);
	return target ? obs_source_get_color_space(target, count, preferred_spaces) : GS_CS_SRGB;
}

static bool add_audio_source(void *param, obs_source_t *source)
{
	obs_property_t *list = param;
	if (obs_source_get_output_flags(source) & OBS_SOURCE_AUDIO) {
		const char *name = obs_source_get_name(source);
		obs_property_list_add_string(list, name, name);
	}
	return true;
}

static obs_properties_t *sr_scene_capture_properties(void *data)
{
	UNUSED_PARAMETER(data);
	obs_properties_t *props = sr_capture_info.get_properties(NULL);
	obs_properties_remove_by_name(props, "sr_credit"); /* goes last */

	obs_property_t *p = obs_properties_add_list(props, S_AUDIO_SOURCE, obs_module_text("AudioSource"),
						    OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(p, obs_module_text("AudioSource.None"), "");
	obs_enum_sources(add_audio_source, p);
	obs_property_set_long_description(p, obs_module_text("AudioSource.Tip"));

	p = obs_properties_add_list(props, S_MAX_HEIGHT, obs_module_text("MaxHeight"), OBS_COMBO_TYPE_LIST,
				    OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(p, obs_module_text("MaxHeight.Source"), 0);
	obs_property_list_add_int(p, "1080p", 1080);
	obs_property_list_add_int(p, "720p", 720);
	obs_property_set_long_description(p, obs_module_text("MaxHeight.Tip"));

	char credit[256];
	obs_properties_add_text(props, "sr_credit", sr_plugin_credit_html(credit, sizeof(credit)), OBS_TEXT_INFO);
	return props;
}

static void sr_scene_capture_defaults(obs_data_t *settings)
{
	sr_capture_info.get_defaults(settings);
	obs_data_set_default_string(settings, S_AUDIO_SOURCE, "");
	obs_data_set_default_int(settings, S_MAX_HEIGHT, 0);
}

struct obs_source_info sr_scene_capture_info = {
	.id = SR_SCENE_CAPTURE_ID,
	.type = OBS_SOURCE_TYPE_FILTER,
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_SRGB,
	.get_name = sr_scene_capture_get_name,
	.create = sr_scene_capture_create,
	.destroy = sr_scene_capture_destroy,
	.update = sr_scene_capture_update,
	.get_defaults = sr_scene_capture_defaults,
	.get_properties = sr_scene_capture_properties,
	.video_tick = sr_scene_capture_tick,
	.video_render = sr_scene_capture_render,
	.video_get_color_space = sr_scene_capture_color_space,
	.filter_add = sr_scene_capture_filter_add,
	.filter_remove = sr_scene_capture_filter_remove,
};
