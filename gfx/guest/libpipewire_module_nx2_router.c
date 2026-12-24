/* SPDX-License-Identifier: GPL-2.0-or-later
 * libpipewire-module-nx2-router.so - Native zero-overhead Switch 2 Audio Sink
 * & Auto-Router inside PipeWire's single process (NX2Linux 0.6.3).
 *
 * 1. Registers a native PipeWire Audio/Sink ("nx2_switch2_audio") using
 *    pw_stream (48 kHz stereo S16LE) that streams mixed PCM directly into
 *    Switch 2's Horizon audout via NX2_SYS_AUDIO_OPEN / WRITE / CTL —
 *    zero external daemons, zero WirePlumber, zero /dev/snd dependency.
 * 2. Watches PipeWire's registry and automatically links every playback
 *    stream ("Stream/Output/Audio" from paplay, KDE Plasma, Firefox, Qt
 *    Multimedia, SDL2, MPV, pw-play) to nx2_switch2_audio's input ports.
 * 3. Links every video consumer to the stream it names (node.target): the
 *    window previews of Plasma's task bar are KWin screencasts. Elsewhere
 *    WirePlumber does that.
 * 4. Tells every program that wants to record that there is no source.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <pipewire/pipewire.h>
#include <pipewire/impl.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/param.h>
#include <spa/param/props.h>
#include <spa/pod/builder.h>
#include <spa/utils/dict.h>
#include <spa/utils/string.h>

#include "../../host/include/nx2hw.h"

#define MAX_NODES 256
#define MAX_PORTS 512
#define MAX_LINKS 256

struct tracked_node {
	uint32_t id;
	int used;
	int is_sink;
	int is_stream;
	uint32_t video_target;   /* a video consumer: the node it wants, else 0 */
};

struct tracked_port {
	uint32_t id;
	uint32_t node_id;
	int used;
	int is_input;  /* 1 = input (in), 0 = output (out) */
	int channel;   /* 0 = FL/MONO, 1 = FR, -1 = other */
	int is_mono;   /* 1 only if explicitly MONO */
};

struct tracked_link {
	uint32_t out_port;
	uint32_t in_port;
	struct pw_proxy *proxy;
	struct spa_hook listener;
	int used;
};

struct nx2_router {
	struct pw_context *context;
	struct pw_impl_module *module;
	struct spa_hook mod_listener;
	struct spa_hook context_listener;

	struct pw_core *core;
	struct spa_hook core_listener;
	struct pw_registry *registry;
	struct spa_hook reg_listener;

	struct pw_stream *sink_stream;
	struct spa_hook stream_listener;
	_Atomic int aud_opened;
	uint64_t total_frames;

	char sink_name[128];
	uint32_t sink_node_id;
	uint32_t sink_in_fl;
	uint32_t sink_in_fr;

	struct tracked_node nodes[MAX_NODES];
	struct tracked_port ports[MAX_PORTS];
	struct tracked_link links[MAX_LINKS];
};

/* ---- Native Switch 2 audout pw_stream sink callbacks ---- */
static void on_stream_process(void *data)
{
	struct nx2_router *r = data;
	struct pw_buffer *b = pw_stream_dequeue_buffer(r->sink_stream);
	if (!b)
		return;
	struct spa_buffer *buf = b->buffer;
	if (buf && buf->n_datas > 0 && buf->datas[0].data && buf->datas[0].chunk) {
		uint32_t off = buf->datas[0].chunk->offset;
		uint32_t sz = buf->datas[0].chunk->size;
		if (sz > 0 && !(off & 1u) && !(sz & 3u) && off <= buf->datas[0].maxsize &&
		    sz <= buf->datas[0].maxsize - off) {
			const uint8_t *pcm = (const uint8_t *)buf->datas[0].data + off;
			/* Check for non-silent audio before lazily opening audout */
			int nonzero = r->aud_opened;
			if (!nonzero) {
				const int16_t *s = (const int16_t *)pcm;
				uint32_t n = sz / 2u;
				/* Short sounds and right-only streams must also wake the sink. */
				for (uint32_t i = 0; i < n; i++) {
					if (s[i] != 0) {
						nonzero = 1;
						break;
					}
				}
			}
			if (nonzero) {
				if (!r->aud_opened) {
					if (syscall(NX2_SYS_AUDIO_OPEN, 48000L, 2L) == 0)
						r->aud_opened = 1;
				}
				if (r->aud_opened) {
					long w = syscall(NX2_SYS_AUDIO_WRITE, pcm, (size_t)sz);
					if (w > 0)
						r->total_frames += (uint64_t)w / 4u;
					else
						r->aud_opened = 0;   /* reopen on the next audible block */
				}
			}
		}
	}
	pw_stream_queue_buffer(r->sink_stream, b);
}

static void on_stream_state_changed(void *data, enum pw_stream_state old,
				    enum pw_stream_state state, const char *error)
{
	struct nx2_router *r = data;
	pw_log_info("nx2-router: sink stream state %s -> %s%s%s",
		    pw_stream_state_as_string(old), pw_stream_state_as_string(state),
		    error ? " err=" : "", error ? error : "");
	if (state == PW_STREAM_STATE_PAUSED && r->aud_opened) {
		syscall(NX2_SYS_AUDIO_CTL, NX2_AUDIO_OP_FLUSH, NULL);
	}
}

static void on_stream_destroy(void *data)
{
	struct nx2_router *r = data;
	spa_hook_remove(&r->stream_listener);
	r->sink_stream = NULL;
}

static const struct pw_stream_events sink_stream_events = {
	PW_VERSION_STREAM_EVENTS,
	.destroy = on_stream_destroy,
	.state_changed = on_stream_state_changed,
	.process = on_stream_process,
};

/* ---- Auto-router registry logic ---- */
static int parse_channel(const char *ch, const char *name)
{
	if (ch) {
		if (!strcasecmp(ch, "FL") || !strcasecmp(ch, "MONO") || !strcasecmp(ch, "AUX0") || !strcasecmp(ch, "0"))
			return 0;
		if (!strcasecmp(ch, "FR") || !strcasecmp(ch, "AUX1") || !strcasecmp(ch, "1"))
			return 1;
	}
	if (name) {
		if (strstr(name, "FL") || strstr(name, "MONO") || strstr(name, "_0") || strstr(name, "left"))
			return 0;
		if (strstr(name, "FR") || strstr(name, "_1") || strstr(name, "right"))
			return 1;
	}
	return -1;
}

static struct tracked_node *find_node(struct nx2_router *r, uint32_t id)
{
	for (int i = 0; i < MAX_NODES; i++)
		if (r->nodes[i].used && r->nodes[i].id == id)
			return &r->nodes[i];
	return NULL;
}

static int link_exists(struct nx2_router *r, uint32_t out_p, uint32_t in_p)
{
	for (int i = 0; i < MAX_LINKS; i++)
		if (r->links[i].used && r->links[i].out_port == out_p && r->links[i].in_port == in_p)
			return 1;
	return 0;
}

static void on_link_removed(void *data)
{
	struct tracked_link *lk = data;
	if (lk->proxy)
		pw_proxy_destroy(lk->proxy);
}

static void on_link_destroy(void *data)
{
	struct tracked_link *lk = data;
	spa_hook_remove(&lk->listener);
	lk->proxy = NULL;
	lk->out_port = 0;
	lk->in_port = 0;
	lk->used = 0;
}

static const struct pw_proxy_events link_proxy_events = {
	PW_VERSION_PROXY_EVENTS,
	.removed = on_link_removed,
	.destroy = on_link_destroy,
};

static void create_link(struct nx2_router *r, uint32_t out_node, uint32_t out_port,
			uint32_t in_node, uint32_t in_port)
{
	if (!r->core || !out_port || !in_port || link_exists(r, out_port, in_port))
		return;
	int slot = -1;
	for (int i = 0; i < MAX_LINKS; i++) {
		if (!r->links[i].used) {
			slot = i;
			break;
		}
	}
	if (slot < 0)
		return;

	struct pw_properties *props = pw_properties_new(
		PW_KEY_LINK_PASSIVE, "false",
		PW_KEY_OBJECT_LINGER, "false",
		NULL);
	if (!props)
		return;
	pw_properties_setf(props, PW_KEY_LINK_OUTPUT_NODE, "%u", out_node);
	pw_properties_setf(props, PW_KEY_LINK_OUTPUT_PORT, "%u", out_port);
	pw_properties_setf(props, PW_KEY_LINK_INPUT_NODE, "%u", in_node);
	pw_properties_setf(props, PW_KEY_LINK_INPUT_PORT, "%u", in_port);

	struct pw_proxy *p = pw_core_create_object(r->core,
						   "link-factory",
						   PW_TYPE_INTERFACE_Link,
						   PW_VERSION_LINK,
						   &props->dict, 0);
	pw_properties_free(props);
	if (p) {
		r->links[slot].used = 1;
		r->links[slot].out_port = out_port;
		r->links[slot].in_port = in_port;
		r->links[slot].proxy = p;
		memset(&r->links[slot].listener, 0, sizeof(r->links[slot].listener));
		pw_proxy_add_listener(p, &r->links[slot].listener, &link_proxy_events, &r->links[slot]);
		pw_log_info("nx2-router: linked stream %u:%u -> sink %u:%u",
			    out_node, out_port, in_node, in_port);
	}
}

static uint32_t port_of(struct nx2_router *r, uint32_t node, int is_input)
{
	for (int i = 0; i < MAX_PORTS; i++)
		if (r->ports[i].used && r->ports[i].node_id == node && r->ports[i].is_input == is_input)
			return r->ports[i].id;
	return 0;
}

static void link_video(struct nx2_router *r)
{
	for (int i = 0; i < MAX_NODES; i++) {
		struct tracked_node *n = &r->nodes[i];
		if (!n->used || !n->video_target)
			continue;
		uint32_t out = port_of(r, n->video_target, 0), in = port_of(r, n->id, 1);
		if (out && in)
			create_link(r, n->video_target, out, n->id, in);
	}
}

/* The wanted node is not among the properties a registry event carries:
 * read it from the node itself, this module lives in the daemon. A target
 * is a node id (node.target) or an object serial (target.object). */
static uint32_t video_target(struct nx2_router *r, uint32_t id)
{
	struct pw_global *g = r->context ? pw_context_find_global(r->context, id) : NULL;
	struct pw_impl_node *node = g ? pw_global_get_object(g) : NULL;
	const struct pw_properties *p = node ? pw_impl_node_get_properties(node) : NULL;
	const char *t = p ? pw_properties_get(p, "node.target") : NULL;
	if (t)
		return (uint32_t)strtoul(t, NULL, 10);
	t = p ? pw_properties_get(p, PW_KEY_TARGET_OBJECT) : NULL;
	uint64_t serial = t ? strtoull(t, NULL, 10) : 0;
	for (int i = 0; serial && i < MAX_PORTS; i++) {
		struct pw_global *o = r->ports[i].used ? pw_context_find_global(r->context, r->ports[i].node_id) : NULL;
		if (o && pw_global_get_serial(o) == serial)
			return r->ports[i].node_id;
	}
	return 0;
}

static void link_all_matching(struct nx2_router *r)
{
	link_video(r);
	if (!r->sink_node_id || (!r->sink_in_fl && !r->sink_in_fr))
		return;
	for (int i = 0; i < MAX_PORTS; i++) {
		struct tracked_port *op = &r->ports[i];
		if (!op->used || op->is_input)
			continue;
		struct tracked_node *n = find_node(r, op->node_id);
		if (!n || !n->is_stream)
			continue;
		if (op->channel == 0) {
			if (r->sink_in_fl)
				create_link(r, op->node_id, op->id, r->sink_node_id, r->sink_in_fl);
			if (op->is_mono && r->sink_in_fr)
				create_link(r, op->node_id, op->id, r->sink_node_id, r->sink_in_fr);
		} else if (op->channel == 1) {
			if (r->sink_in_fr)
				create_link(r, op->node_id, op->id, r->sink_node_id, r->sink_in_fr);
			else if (r->sink_in_fl)
				create_link(r, op->node_id, op->id, r->sink_node_id, r->sink_in_fl);
		} else if (r->sink_in_fl) {
			create_link(r, op->node_id, op->id, r->sink_node_id, r->sink_in_fl);
		}
	}
}

/* Configure a PipeWire adapter node's PortConfig directly in-process from
 * "none" -> "dsp" (2ch 48kHz F32P) so its playback/output ports instantiate
 * immediately without needing WirePlumber. */
static void configure_node_dsp(struct nx2_router *r, uint32_t id, enum spa_direction dir)
{
	if (!r->context)
		return;
	struct pw_global *g = pw_context_find_global(r->context, id);
	if (!g)
		return;
	struct pw_impl_node *node = pw_global_get_object(g);
	if (!node)
		return;

	uint8_t fmt_buf[256], cfg_buf[512];
	struct spa_pod_builder fb = SPA_POD_BUILDER_INIT(fmt_buf, sizeof(fmt_buf));
	struct spa_audio_info_raw ainfo = {
		.format = SPA_AUDIO_FORMAT_F32P,
		.rate = 48000,
		.channels = 2,
		.position = { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR },
	};
	struct spa_pod *fmt_pod = spa_format_audio_raw_build(&fb, SPA_PARAM_Format, &ainfo);

	struct spa_pod_builder cb = SPA_POD_BUILDER_INIT(cfg_buf, sizeof(cfg_buf));
	struct spa_pod_frame f;
	spa_pod_builder_push_object(&cb, &f, SPA_TYPE_OBJECT_ParamPortConfig, SPA_PARAM_PortConfig);
	spa_pod_builder_add(&cb,
			    SPA_PARAM_PORT_CONFIG_direction, SPA_POD_Id(dir),
			    SPA_PARAM_PORT_CONFIG_mode, SPA_POD_Id(SPA_PARAM_PORT_CONFIG_MODE_dsp),
			    SPA_PARAM_PORT_CONFIG_monitor, SPA_POD_Bool(false),
			    SPA_PARAM_PORT_CONFIG_control, SPA_POD_Bool(false),
			    SPA_PARAM_PORT_CONFIG_format, SPA_POD_Pod(fmt_pod),
			    0);
	struct spa_pod *cfg_pod = spa_pod_builder_pop(&cb, &f);

	int rc = pw_impl_node_set_param(node, SPA_PARAM_PortConfig, 0, cfg_pod);
	pw_log_info("nx2-router: set_param DSP PortConfig on node %u (dir=%s) rc=%d",
		    id, dir == SPA_DIRECTION_INPUT ? "in" : "out", rc);
}

/* No sound comes in here. Say so, in the words of WirePlumber: without an
 * answer ALSA's module for PipeWire waits for ever for the format of the
 * stream (Audacity tries to record when it starts, and never got further). */
static void refuse_recording(struct nx2_router *r, uint32_t id, const struct spa_dict *props)
{
	const char *owner = spa_dict_lookup(props, PW_KEY_CLIENT_ID);
	struct pw_client *c = owner ? pw_registry_bind(r->registry, (uint32_t)strtoul(owner, NULL, 10),
						       PW_TYPE_INTERFACE_Client, PW_VERSION_CLIENT, 0) : NULL;
	if (!c)
		return;
	pw_client_error(c, id, -ENOENT, "no target node available");
	pw_proxy_destroy((struct pw_proxy *)c);
}

static void on_global(void *data, uint32_t id, uint32_t permissions,
		      const char *type, uint32_t version, const struct spa_dict *props)
{
	(void)permissions;
	(void)version;
	struct nx2_router *r = data;
	if (!props || !type)
		return;

	if (spa_streq(type, PW_TYPE_INTERFACE_Node)) {
		const char *mclass = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
		const char *nname = spa_dict_lookup(props, PW_KEY_NODE_NAME);
		int is_sink = 0, is_stream = 0;
		if (mclass && spa_streq(mclass, "Audio/Sink") &&
		    ((nname && spa_streq(nname, r->sink_name)) || r->sink_node_id == 0)) {
			is_sink = 1;
			r->sink_node_id = id;
			pw_log_info("nx2-router: registered sink node %u (%s)", id, nname ? nname : "?");
			configure_node_dsp(r, id, SPA_DIRECTION_INPUT);
		} else if (mclass && strstr(mclass, "Stream/Output/Audio")) {
			is_stream = 1;
			pw_log_info("nx2-router: detected playback stream node %u (%s)", id, nname ? nname : "?");
			configure_node_dsp(r, id, SPA_DIRECTION_OUTPUT);
		} else if (mclass && spa_streq(mclass, "Stream/Input/Audio")) {
			pw_log_info("nx2-router: no source for recording stream node %u (%s)", id, nname ? nname : "?");
			refuse_recording(r, id, props);
		}
		uint32_t target = mclass && spa_streq(mclass, "Stream/Input/Video") ? video_target(r, id) : 0;
		if (target)
			pw_log_info("nx2-router: video consumer %u (%s) wants node %u", id, nname ? nname : "?", target);
		if (is_sink || is_stream || target) {
			for (int i = 0; i < MAX_NODES; i++) {
				if (!r->nodes[i].used) {
					r->nodes[i].used = 1;
					r->nodes[i].id = id;
					r->nodes[i].is_sink = is_sink;
					r->nodes[i].is_stream = is_stream;
					r->nodes[i].video_target = target;
					break;
				}
			}
			link_all_matching(r);
		}
		return;
	}

	if (spa_streq(type, PW_TYPE_INTERFACE_Port)) {
		const char *nid_s = spa_dict_lookup(props, PW_KEY_NODE_ID);
		const char *dir = spa_dict_lookup(props, PW_KEY_PORT_DIRECTION);
		const char *ch = spa_dict_lookup(props, PW_KEY_AUDIO_CHANNEL);
		const char *pname = spa_dict_lookup(props, PW_KEY_PORT_NAME);
		if (!nid_s || !dir)
			return;
		uint32_t nid = (uint32_t)strtoul(nid_s, NULL, 10);
		int is_in = spa_streq(dir, "in");
		int chan = parse_channel(ch, pname);

		for (int i = 0; i < MAX_PORTS; i++) {
			if (!r->ports[i].used) {
				r->ports[i].used = 1;
				r->ports[i].id = id;
				r->ports[i].node_id = nid;
				r->ports[i].is_input = is_in;
				r->ports[i].channel = chan;
				r->ports[i].is_mono = (ch && !strcasecmp(ch, "MONO")) ||
						      (pname && strstr(pname, "MONO") != NULL);
				break;
			}
		}

		if (is_in && nid == r->sink_node_id) {
			if (chan == 0 || (chan < 0 && !r->sink_in_fl))
				r->sink_in_fl = id;
			else if (chan == 1 || (chan < 0 && !r->sink_in_fr))
				r->sink_in_fr = id;
			pw_log_info("nx2-router: sink input port %u (ch=%d name=%s)", id, chan, pname ? pname : "?");
		}
		link_all_matching(r);
	}
}

static void on_global_remove(void *data, uint32_t id)
{
	struct nx2_router *r = data;
	if (r->sink_node_id == id) {
		r->sink_node_id = 0;
		r->sink_in_fl = 0;
		r->sink_in_fr = 0;
	}
	if (r->sink_in_fl == id) r->sink_in_fl = 0;
	if (r->sink_in_fr == id) r->sink_in_fr = 0;
	for (int i = 0; i < MAX_NODES; i++)
		if (r->nodes[i].used && r->nodes[i].id == id)
			r->nodes[i].used = 0;
	for (int i = 0; i < MAX_PORTS; i++) {
		if (r->ports[i].used && r->ports[i].id == id) {
			r->ports[i].used = 0;
		}
	}
}

static const struct pw_registry_events reg_events = {
	PW_VERSION_REGISTRY_EVENTS,
	.global = on_global,
	.global_remove = on_global_remove,
};

static void on_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
	(void)data;
	pw_log_warn("nx2-router: core error id=%u seq=%d res=%d: %s", id, seq, res, message ? message : "");
}

static const struct pw_core_events core_events = {
	PW_VERSION_CORE_EVENTS,
	.error = on_core_error,
};

/* pw_context_destroy disconnects self clients before unloading modules.
 * A late pw_stream_destroy then dereferences a stream without a core.
 * Release proxies while the client is still connected, on either teardown
 * path. Only the module listener owns and frees the router. */
static void router_disconnect(void *data)
{
	struct nx2_router *r = data;
	if (!r->core)
		return;
	spa_hook_remove(&r->context_listener);
	spa_hook_remove(&r->reg_listener);
	for (int i = 0; i < MAX_LINKS; i++) {
		if (r->links[i].used && r->links[i].proxy) {
			pw_proxy_destroy(r->links[i].proxy);
			r->links[i].proxy = NULL;
			r->links[i].used = 0;
		}
	}
	if (r->sink_stream) {
		spa_hook_remove(&r->stream_listener);
		pw_stream_destroy(r->sink_stream);
		r->sink_stream = NULL;
	}
	if (r->aud_opened) {
		syscall(NX2_SYS_AUDIO_CTL, NX2_AUDIO_OP_FLUSH, NULL);
		r->aud_opened = 0;
	}
	pw_proxy_destroy((struct pw_proxy *)r->registry);
	r->registry = NULL;
	spa_hook_remove(&r->core_listener);
	pw_core_disconnect(r->core);
	r->core = NULL;
}

static const struct pw_context_events context_events = {
	PW_VERSION_CONTEXT_EVENTS,
	.destroy = router_disconnect,
};

static void on_module_destroy(void *data)
{
	struct nx2_router *r = data;
	spa_hook_remove(&r->mod_listener);
	router_disconnect(r);
	free(r);
}

static const struct pw_impl_module_events mod_events = {
	PW_VERSION_IMPL_MODULE_EVENTS,
	.destroy = on_module_destroy,
};

SPA_EXPORT
int pipewire__module_init(struct pw_impl_module *module, const char *args)
{
	struct pw_context *ctx = pw_impl_module_get_context(module);
	struct nx2_router *r = calloc(1, sizeof(*r));
	if (!r)
		return -ENOMEM;
	r->context = ctx;
	r->module = module;
	snprintf(r->sink_name, sizeof(r->sink_name), "nx2_switch2_audio");
	if (args && *args) {
		struct pw_properties *p = pw_properties_new_string(args);
		if (p) {
			const char *sn = pw_properties_get(p, "sink.name");
			if (sn && *sn)
				snprintf(r->sink_name, sizeof(r->sink_name), "%.127s", sn);
			pw_properties_free(p);
		}
	}

	struct pw_properties *cprops = pw_properties_new(
		PW_KEY_APP_NAME, "NX2Linux Audio Router",
		PW_KEY_CLIENT_ACCESS, "unrestricted",
		NULL);
	r->core = pw_context_connect_self(ctx, cprops, 0);
	if (!r->core) {
		int err = -errno;
		pw_log_error("nx2-router: pw_context_connect_self failed: %s", strerror(-err));
		free(r);
		return err ? err : -EIO;
	}
	pw_core_add_listener(r->core, &r->core_listener, &core_events, r);
	r->registry = pw_core_get_registry(r->core, PW_VERSION_REGISTRY, 0);
	if (!r->registry) {
		pw_core_disconnect(r->core);
		free(r);
		return -ENOMEM;
	}
	pw_registry_add_listener(r->registry, &r->reg_listener, &reg_events, r);

	/* Create native Switch 2 Audio/Sink pw_stream with playback_FL / playback_FR ports */
	struct pw_properties *sprops = pw_properties_new(
		PW_KEY_MEDIA_TYPE, "Audio",
		PW_KEY_MEDIA_CATEGORY, "Playback",
		PW_KEY_MEDIA_CLASS, "Audio/Sink",
		PW_KEY_NODE_NAME, r->sink_name,
		PW_KEY_NODE_DESCRIPTION, "Nintendo Switch 2 Audio (audout)",
		PW_KEY_NODE_NICK, "Switch 2 Audio",
		PW_KEY_NODE_VIRTUAL, "false",
		PW_KEY_AUDIO_CHANNELS, "2",
		SPA_KEY_AUDIO_POSITION, "FL,FR",
		PW_KEY_PRIORITY_SESSION, "2000",
		PW_KEY_PRIORITY_DRIVER, "2000",
		NULL);
	r->sink_stream = pw_stream_new(r->core, r->sink_name, sprops);
	if (!r->sink_stream) {
		pw_log_error("nx2-router: pw_stream_new failed");
		pw_proxy_destroy((struct pw_proxy *)r->registry);
		pw_core_disconnect(r->core);
		free(r);
		return -ENOMEM;
	}
	pw_stream_add_listener(r->sink_stream, &r->stream_listener, &sink_stream_events, r);

	uint8_t pod_buf[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
	struct spa_audio_info_raw info = {
		.format = SPA_AUDIO_FORMAT_S16,
		.rate = 48000,
		.channels = 2,
		.position = { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR },
	};
	const struct spa_pod *params[1];
	params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info);
	int rc = pw_stream_connect(r->sink_stream,
				   PW_DIRECTION_INPUT,
				   PW_ID_ANY,
				   PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS,
				   params, 1);
	if (rc < 0) {
		pw_log_error("nx2-router: pw_stream_connect failed: %d", rc);
		pw_stream_destroy(r->sink_stream);
		pw_proxy_destroy((struct pw_proxy *)r->registry);
		pw_core_disconnect(r->core);
		free(r);
		return rc;
	}

	pw_context_add_listener(ctx, &r->context_listener, &context_events, r);
	pw_impl_module_add_listener(module, &r->mod_listener, &mod_events, r);
	pw_impl_module_update_properties(module, &SPA_DICT_INIT_ARRAY(((struct spa_dict_item[]){
		{ PW_KEY_MODULE_DESCRIPTION, "NX2Linux Switch 2 native audout sink & auto-router" },
		{ PW_KEY_MODULE_VERSION, "0.6.3" },
	})));
	pw_log_info("nx2-router: native Switch 2 sink '%s' + auto-router active", r->sink_name);
	return 0;
}
