#include <AudioToolbox/AudioQueue.h>
#include <CoreAudio/AudioHardware.h>

typedef struct {
    AudioQueueRef output, input;
} Host;

static void queue_output(void *data, AudioQueueRef queue, AudioQueueBufferRef buffer)
{
    Device *d = data;
    uint32_t frames = buffer->mAudioDataBytesCapacity / d->stride;
    playback(d, buffer->mAudioData, frames);
    buffer->mAudioDataByteSize = frames * d->stride;
    AudioQueueEnqueueBuffer(queue, buffer, 0, NULL);
}

static void queue_input(void *data, AudioQueueRef queue, AudioQueueBufferRef buffer,
                        const AudioTimeStamp *time, UInt32 packets,
                        const AudioStreamPacketDescription *description)
{
    (void)time;
    (void)packets;
    (void)description;
    Device *d = data;
    uint32_t bytes = buffer->mAudioDataByteSize;
    if (bytes <= buffer->mAudioDataBytesCapacity)
        capture(d, buffer->mAudioData, bytes / d->stride);
    AudioQueueEnqueueBuffer(queue, buffer, 0, NULL);
}

static bool has_default_device(bool input)
{
    AudioObjectPropertyAddress address = {
        input ? kAudioHardwarePropertyDefaultInputDevice : kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain,
    };
    AudioDeviceID id = kAudioObjectUnknown;
    UInt32 size = sizeof(id);
    return AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, NULL,
                                      &size, &id) == 0 && id != kAudioObjectUnknown;
}

static bool open_queue(Device *d, AudioQueueRef *queue, bool input)
{
    if (!has_default_device(input)) return false;
    AudioStreamBasicDescription format = {
        .mSampleRate = Rate,
        .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked,
        .mBytesPerPacket = d->stride,
        .mFramesPerPacket = 1,
        .mBytesPerFrame = d->stride,
        .mChannelsPerFrame = d->channels,
        .mBitsPerChannel = 32,
    };
    OSStatus status = input ?
        AudioQueueNewInput(&format, queue_input, d, NULL, NULL, 0, queue) :
        AudioQueueNewOutput(&format, queue_output, d, NULL, NULL, 0, queue);
    if (status != 0) return false;
    for (unsigned i = 0; i < 3; ++i) {
        AudioQueueBufferRef buffer;
        if (AudioQueueAllocateBuffer(*queue, Period * d->stride, &buffer) != 0) return false;
        if (!input) {
            memset(buffer->mAudioData, 0, buffer->mAudioDataBytesCapacity);
            buffer->mAudioDataByteSize = buffer->mAudioDataBytesCapacity;
        }
        if (AudioQueueEnqueueBuffer(*queue, buffer, 0, NULL) != 0) return false;
    }
    return true;
}

static void close_queue(AudioQueueRef queue)
{
    if (queue) {
        AudioQueueStop(queue, true);
        AudioQueueDispose(queue, true);
    }
}

static void host_stop(Device *d)
{
    Host *host = d->host;
    close_queue(host->output);
    close_queue(host->input);
    free(host);
    d->host = NULL;
}

static bool host_start(Device *d)
{
    Host *host = calloc(1, sizeof(*host));
    if (!host) return false;
    d->host = host;
    bool ok = (d->mode == Capture || open_queue(d, &host->output, false)) &&
              (d->mode == Playback || open_queue(d, &host->input, true)) &&
              (!host->output || AudioQueueStart(host->output, NULL) == 0) &&
              (!host->input || AudioQueueStart(host->input, NULL) == 0);
    if (!ok) host_stop(d);
    return ok;
}
