#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <pipewire/pipewire.h>
#ifndef ECHRNG
#define ECHRNG ENOTRECOVERABLE
#endif
#include <spa/param/audio/format-utils.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { rate = 48000, queue_frames = 512, ring_frames = 4096 };

struct bridge;

struct endpoint {
	struct bridge *bridge;
	bool capture;
	unsigned channels;
	const char *device_uid;	/* NULL = macOS default device */
	const char *node_name;
	const char *description;
	struct pw_stream *stream;
	struct spa_hook listener;
	AudioQueueRef queue;
	AudioQueueBufferRef buffers[2];
	atomic_bool running;
	atomic_uint_fast64_t read_frame, write_frame;
	float samples[ring_frames * 2];
};

struct bridge {
	struct pw_main_loop *loop;
	struct endpoint output, input;
	int status;
};

static unsigned frame_bytes(const struct endpoint *end)
{
	return end->channels * sizeof(float);
}

static void ring_copy(struct endpoint *end, uint64_t cursor, void *data,
		unsigned frames, bool push)
{
	unsigned start = cursor % ring_frames;
	unsigned first = SPA_MIN(frames, ring_frames - start);
	unsigned stride = frame_bytes(end);
	char *buffer = data;
	float *ring = end->samples + start * end->channels;

	if (push) {
		memcpy(ring, buffer, first * stride);
		memcpy(end->samples, buffer + first * stride, (frames - first) * stride);
	} else {
		memcpy(buffer, ring, first * stride);
		memcpy(buffer + first * stride, end->samples, (frames - first) * stride);
	}
}

static void ring_push(struct endpoint *end, const void *data, unsigned frames)
{
	uint64_t write = atomic_load_explicit(&end->write_frame, memory_order_relaxed);
	uint64_t read = atomic_load_explicit(&end->read_frame, memory_order_acquire);
	frames = SPA_MIN(frames, ring_frames - (write - read));
	ring_copy(end, write, (void *)data, frames, true);
	atomic_store_explicit(&end->write_frame, write + frames, memory_order_release);
}

static void ring_pull(struct endpoint *end, void *data, unsigned frames)
{
	uint64_t read = atomic_load_explicit(&end->read_frame, memory_order_relaxed);
	uint64_t write = atomic_load_explicit(&end->write_frame, memory_order_acquire);
	/* Keep latency bounded when the PipeWire and hardware clocks drift. */
	if (write - read > SPA_MAX(3 * queue_frames, frames))
		read = write - SPA_MAX(2 * queue_frames, frames);
	unsigned count = SPA_MIN(frames, write - read);
	unsigned stride = frame_bytes(end);

	ring_copy(end, read, data, count, false);
	memset((char *)data + count * stride, 0, (frames - count) * stride);
	atomic_store_explicit(&end->read_frame, read + count, memory_order_release);
}

static void on_output(void *data, AudioQueueRef queue, AudioQueueBufferRef buffer)
{
	struct endpoint *end = data;
	if (!atomic_load_explicit(&end->running, memory_order_relaxed))
		return;

	ring_pull(end, buffer->mAudioData, queue_frames);
	buffer->mAudioDataByteSize = queue_frames * frame_bytes(end);
	AudioQueueEnqueueBuffer(queue, buffer, 0, NULL);
}

static void on_input(void *data, AudioQueueRef queue, AudioQueueBufferRef buffer,
		const AudioTimeStamp *time, UInt32 packets, const AudioStreamPacketDescription *desc)
{
	struct endpoint *end = data;
	(void)time; (void)packets; (void)desc;
	if (!atomic_load_explicit(&end->running, memory_order_relaxed))
		return;

	ring_push(end, buffer->mAudioData, buffer->mAudioDataByteSize / frame_bytes(end));
	AudioQueueEnqueueBuffer(queue, buffer, 0, NULL);
}

static void on_process(void *data)
{
	struct endpoint *end = data;
	struct pw_buffer *pw_buffer = pw_stream_dequeue_buffer(end->stream);
	if (pw_buffer == NULL)
		return;

	struct spa_data *pcm = &pw_buffer->buffer->datas[0];
	unsigned stride = frame_bytes(end);

	if (pcm->data && pcm->maxsize >= stride) {
		if (end->capture) {
			unsigned frames = pcm->maxsize / stride;
			if (pw_buffer->requested)
				frames = SPA_MIN(frames, pw_buffer->requested);
			else
				frames = SPA_MIN(frames, queue_frames);
			ring_pull(end, pcm->data, frames);
			*pcm->chunk = (struct spa_chunk){
				.offset = 0, .stride = stride, .size = frames * stride,
			};
			pw_buffer->size = frames;
		} else {
			unsigned offset = pcm->chunk->offset % pcm->maxsize;
			unsigned size = SPA_MIN(pcm->chunk->size, pcm->maxsize - offset);
			if (!(pcm->chunk->flags & (SPA_CHUNK_FLAG_CORRUPTED | SPA_CHUNK_FLAG_EMPTY)))
				ring_push(end, (char *)pcm->data + offset, size / stride);
		}
	}

	pw_stream_queue_buffer(end->stream, pw_buffer);
}

static const char *endpoint_name(const struct endpoint *end)
{
	return end->capture ? "input" : "output";
}

static void fail(struct endpoint *end, const char *operation, OSStatus error)
{
	fprintf(stderr, "%s: %s failed (%d)\n", endpoint_name(end), operation, (int)error);
	end->bridge->status = 1;
	pw_main_loop_quit(end->bridge->loop);
}

static void set_running(struct endpoint *end, bool running)
{
	if (running == atomic_load(&end->running))
		return;

	atomic_store(&end->running, running);
	if (!running) {
		AudioQueueStop(end->queue, true);
		if (!end->capture)
			atomic_store(&end->read_frame, atomic_load(&end->write_frame));
		return;
	}

	for (unsigned i = 0; i < SPA_N_ELEMENTS(end->buffers); i++) {
		AudioQueueBufferRef buffer = end->buffers[i];
		if (!end->capture) {
			buffer->mAudioDataByteSize = buffer->mAudioDataBytesCapacity;
			memset(buffer->mAudioData, 0, buffer->mAudioDataByteSize);
		}
		OSStatus error = AudioQueueEnqueueBuffer(end->queue, buffer, 0, NULL);
		if (error) {
			fail(end, "AudioQueueEnqueueBuffer", error);
			return;
		}
	}
	OSStatus error = AudioQueueStart(end->queue, NULL);
	if (error)
		fail(end, "AudioQueueStart", error);
}

static void on_state(void *data, enum pw_stream_state old, enum pw_stream_state state,
		const char *error)
{
	struct endpoint *end = data;
	(void)old;

	set_running(end, state == PW_STREAM_STATE_STREAMING);
	if (state == PW_STREAM_STATE_ERROR) {
		fprintf(stderr, "%s: %s\n", endpoint_name(end), error ? error : "PipeWire stream error");
		end->bridge->status = 1;
		pw_main_loop_quit(end->bridge->loop);
	}
}

static const struct pw_stream_events stream_events = {
	PW_VERSION_STREAM_EVENTS,
	.state_changed = on_state,
	.process = on_process,
};

/* Resolve a device UID to an AudioDeviceID, or the current default device
 * for the scope when uid is NULL. Returns kAudioObjectUnknown on failure. */
static AudioDeviceID resolve_device(const char *uid, bool capture)
{
	AudioObjectPropertyAddress address = {
		capture ? kAudioHardwarePropertyDefaultInputDevice :
			  kAudioHardwarePropertyDefaultOutputDevice,
		kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain,
	};
	AudioDeviceID device = kAudioObjectUnknown;
	UInt32 size = sizeof(device);

	if (uid == NULL)
		return AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, NULL,
				&size, &device) ? kAudioObjectUnknown : device;

	address.mSelector = kAudioHardwarePropertyDevices;
	if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &address, 0, NULL, &size))
		return kAudioObjectUnknown;
	AudioDeviceID *devices = malloc(size);
	if (devices == NULL)
		return kAudioObjectUnknown;

	CFStringRef wanted = CFStringCreateWithCString(NULL, uid, kCFStringEncodingUTF8);
	AudioDeviceID found = kAudioObjectUnknown;
	if (wanted != NULL &&
	    !AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, NULL, &size, devices)) {
		AudioObjectPropertyAddress uid_address = {
			kAudioDevicePropertyDeviceUID,
			kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain,
		};
		for (unsigned i = 0; i < size / sizeof(AudioDeviceID); i++) {
			CFStringRef device_uid = NULL;
			UInt32 uid_size = sizeof(device_uid);
			if (AudioObjectGetPropertyData(devices[i], &uid_address, 0, NULL,
					&uid_size, &device_uid) || device_uid == NULL)
				continue;
			bool match = CFStringCompare(device_uid, wanted, 0) == kCFCompareEqualTo;
			CFRelease(device_uid);
			if (match) {
				found = devices[i];
				break;
			}
		}
	}
	if (wanted != NULL)
		CFRelease(wanted);
	free(devices);
	return found;
}

static unsigned device_channels(AudioDeviceID device, bool capture)
{
	if (device == kAudioObjectUnknown)
		return 0;

	AudioObjectPropertyAddress address = {
		kAudioDevicePropertyStreamConfiguration,
		capture ? kAudioDevicePropertyScopeInput : kAudioDevicePropertyScopeOutput,
		kAudioObjectPropertyElementMain,
	};
	UInt32 size = 0;
	if (AudioObjectGetPropertyDataSize(device, &address, 0, NULL, &size))
		return 0;
	AudioBufferList *list = malloc(size);
	if (list == NULL)
		return 0;

	unsigned channels = 0;
	if (!AudioObjectGetPropertyData(device, &address, 0, NULL, &size, list)) {
		for (unsigned i = 0; i < list->mNumberBuffers; i++)
			channels += list->mBuffers[i].mNumberChannels;
	}
	free(list);
	return SPA_MIN(channels, 2u);
}

static bool set_queue_device(struct endpoint *end)
{
	if (end->device_uid == NULL)
		return true;

	CFStringRef uid = CFStringCreateWithCString(NULL, end->device_uid, kCFStringEncodingUTF8);
	if (uid == NULL)
		return false;
	OSStatus error = AudioQueueSetProperty(end->queue, kAudioQueueProperty_CurrentDevice,
			&uid, sizeof(CFStringRef));
	CFRelease(uid);
	if (error) {
		fail(end, "AudioQueueSetProperty(CurrentDevice)", error);
		return false;
	}
	return true;
}

static bool start_endpoint(struct endpoint *end, struct bridge *bridge, bool capture,
		const char *device_uid, const char *node_name, const char *description)
{
	end->bridge = bridge;
	end->capture = capture;
	end->device_uid = device_uid;
	end->node_name = node_name != NULL ? node_name :
		(capture ? "coreaudio.input" : "coreaudio.output");
	end->description = description != NULL ? description :
		node_name != NULL ? node_name :
		(capture ? "macOS Default Input" : "macOS Default Output");

	AudioDeviceID device = resolve_device(device_uid, capture);
	if (device == kAudioObjectUnknown) {
		fprintf(stderr, "%s: Core Audio device not found: %s\n",
			capture ? "input" : "output",
			device_uid != NULL ? device_uid : "(default)");
		return false;
	}
	end->channels = device_channels(device, capture);
	if (end->channels == 0 && !capture)
		end->channels = 2;	/* playback fallback, as before */
	if (end->channels == 0) {
		fputs("No Core Audio input device found.\n", stderr);
		return false;
	}

	AudioStreamBasicDescription format = {
		.mSampleRate = rate,
		.mFormatID = kAudioFormatLinearPCM,
		.mFormatFlags = kAudioFormatFlagsNativeFloatPacked,
		.mBytesPerPacket = frame_bytes(end),
		.mFramesPerPacket = 1,
		.mBytesPerFrame = frame_bytes(end),
		.mChannelsPerFrame = end->channels,
		.mBitsPerChannel = 32,
	};
	OSStatus error = capture ?
		AudioQueueNewInput(&format, on_input, end, NULL, NULL, 0, &end->queue) :
		AudioQueueNewOutput(&format, on_output, end, NULL, NULL, 0, &end->queue);
	if (error) {
		fail(end, "creating Core Audio queue", error);
		return false;
	}
	if (!set_queue_device(end))
		return false;

	for (unsigned i = 0; i < SPA_N_ELEMENTS(end->buffers); i++) {
		error = AudioQueueAllocateBuffer(end->queue, queue_frames * frame_bytes(end),
				&end->buffers[i]);
		if (error) {
			fail(end, "AudioQueueAllocateBuffer", error);
			return false;
		}
	}

	end->stream = pw_stream_new_simple(pw_main_loop_get_loop(bridge->loop), "Core Audio",
		pw_properties_new(
			PW_KEY_NODE_NAME, end->node_name,
			PW_KEY_NODE_DESCRIPTION, end->description,
			PW_KEY_MEDIA_CLASS, capture ? "Audio/Source" : "Audio/Sink",
			PW_KEY_MEDIA_TYPE, "Audio",
			PW_KEY_NODE_LATENCY, "512/48000",
			PW_KEY_PRIORITY_SESSION, "1000",
			PW_KEY_NODE_VIRTUAL, "false",
			NULL), &stream_events, end);
	if (end->stream == NULL) {
		fprintf(stderr, "%s: unable to create PipeWire stream: %s\n", endpoint_name(end),
			strerror(errno));
		return false;
	}

	uint8_t storage[256];
	struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
	struct spa_audio_info_raw raw = {
		.format = SPA_AUDIO_FORMAT_F32,
		.channels = end->channels,
		.rate = rate,
		.position = { end->channels == 1 ? SPA_AUDIO_CHANNEL_MONO : SPA_AUDIO_CHANNEL_FL,
			SPA_AUDIO_CHANNEL_FR },
	};
	const struct spa_pod *params[] = {
		spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &raw),
	};
	int result = pw_stream_connect(end->stream, capture ? PW_DIRECTION_OUTPUT : PW_DIRECTION_INPUT,
			PW_ID_ANY, PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS, params, 1);
	if (result < 0) {
		fprintf(stderr, "%s: unable to connect to PipeWire: %s\n", endpoint_name(end),
			strerror(-result));
		return false;
	}
	return true;
}

static void close_endpoint(struct endpoint *end)
{
	if (end->stream)
		pw_stream_destroy(end->stream);
	if (end->queue) {
		atomic_store(&end->running, false);
		AudioQueueDispose(end->queue, true);
	}
}

static void on_signal(void *data, int signal)
{
	(void)signal;
	pw_main_loop_quit(data);
}

int main(int argc, char **argv)
{
	bool playback = true, capture = false;
	const char *in_uid = NULL, *out_uid = NULL;
	const char *in_name = NULL, *out_name = NULL;
	const char *in_desc = NULL, *out_desc = NULL;
	for (int i = 1; i < argc; i++) {
		const char *arg = argv[i];
		const char *value = strchr(arg, '=');
		if (!strcmp(arg, "--input")) {
			capture = true;
		} else if (!strcmp(arg, "--input-only")) {
			playback = false;
			capture = true;
		} else if (value != NULL && !strncmp(arg, "--input-device=", 15)) {
			in_uid = value + 1;
			capture = true;
		} else if (value != NULL && !strncmp(arg, "--output-device=", 16)) {
			out_uid = value + 1;
		} else if (value != NULL && !strncmp(arg, "--input-name=", 13)) {
			in_name = value + 1;
			capture = true;
		} else if (value != NULL && !strncmp(arg, "--output-name=", 14)) {
			out_name = value + 1;
		} else if (value != NULL && !strncmp(arg, "--input-description=", 20)) {
			in_desc = value + 1;
			capture = true;
		} else if (value != NULL && !strncmp(arg, "--output-description=", 21)) {
			out_desc = value + 1;
		} else {
			bool help = !strcmp(arg, "--help");
			fprintf(help ? stdout : stderr,
				"Usage: pw-coreaudio [--input | --input-only]\n"
				"  [--input-device=UID] [--output-device=UID]\n"
				"  [--input-name=NAME] [--output-name=NAME]\n"
				"  [--input-description=TEXT] [--output-description=TEXT]\n");
			return help ? 0 : 2;
		}
		if (value != NULL && value[1] == '\0') {
			fputs("Empty option value.\n", stderr);
			return 2;
		}
	}

	pw_init(NULL, NULL);
	struct bridge bridge = { .loop = pw_main_loop_new(NULL) };
	if (bridge.loop == NULL) {
		fprintf(stderr, "Unable to initialize PipeWire: %s\n", strerror(errno));
		pw_deinit();
		return 1;
	}

	struct pw_loop *loop = pw_main_loop_get_loop(bridge.loop);
	pw_loop_add_signal(loop, SIGINT, on_signal, bridge.loop);
	pw_loop_add_signal(loop, SIGTERM, on_signal, bridge.loop);

	if ((playback && !start_endpoint(&bridge.output, &bridge, false, out_uid, out_name, out_desc)) ||
	    (capture && !start_endpoint(&bridge.input, &bridge, true, in_uid, in_name, in_desc)))
		bridge.status = 1;
	else if (pw_main_loop_run(bridge.loop) < 0)
		bridge.status = 1;

	close_endpoint(&bridge.input);
	close_endpoint(&bridge.output);
	pw_main_loop_destroy(bridge.loop);
	pw_deinit();
	return bridge.status;
}
