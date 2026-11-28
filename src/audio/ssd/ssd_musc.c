#include "ssd/ssd_musc.h"
#include "ssd/ssd_chan.h"
#include "ssd/ssd_err.h"
#include "ssd/ssd_init.h"
#include "ssd/ssd_mem.h"
#include "ssd/ssd_seq.h"
#include "ssd/ssd_wave.h"
#ifdef XENO_PC
#include "ssd/ssd_data.h"
#endif

void SsdInitMusicTrackRec(SsdSequence *sequence);
int SsdGetSeqWorkSize(SsdMusicData *data);
int SsdCheckMidiChannel(SsdSequence *sequence);
void SsdSetDataAddress(SsdSequence *sequence);

#ifdef XENO_PC
/* Optional replacement music (pc/src/pc_audio_mods.c): a replaced sequence
 * runs with every track muted and drives the replacement's playback. */
int pc_music_added(int sequence_id, const void *data);
int pc_music_replaced(int sequence_id);
void pc_music_start(int sequence_id);
void pc_music_disposed(int sequence_id);
void pc_music_state(int sequence_id, int playing, int volume_q15);
static int pc_adding_effect;

static void SsdPcMuteTracks(SsdSequence *sequence)
{
    SsdTrack *track = sequence->tracks;
    int i;

    for (i = 0; i < sequence->track_count; i++, track++) {
        track->attributes |= SSD_TRACK_MUTED;
        if (track->flags != 0 && !(track->flags & SSD_TRACK_MUTED)) {
            track->flags |= SSD_TRACK_MUTED;
            if (track->channel != 0)
                SsdCutoffChannel(track->channel);
        }
    }
}

/* Called every output block on the IOP thread: keeps replaced sequences muted
 * and passes their play state and volume (master ramp x output volume). */
void SsdPcMusicPoll(void)
{
    SsdSequence *sequence;

    for (sequence = SsdWork.sequences; sequence != 0; sequence = sequence->next) {
        int master, output;

        if (sequence->is_effect || !pc_music_replaced(sequence->sequence_id))
            continue;
        SsdPcMuteTracks(sequence);
        master = sequence->master_volume.current.value >> 16;
        master = master < 0 ? 0 : master > 127 ? 127 : master;
        output = sequence->output_volume > 127 ? 127 : sequence->output_volume;
        pc_music_state(sequence->sequence_id, (sequence->flags & SSD_SEQUENCE_PLAYING) != 0,
                       SsdVolumeTable[master] * SsdVolumeTable[output] * 32768 / (127 * 127));
    }
}
#endif

/* Adds a sequence from data and starts it at volume over fade. Returns the sequence id or an error code. */
int SsdPlaySequence(void *data, int volume, int fade)
{
    int sequenceId = SsdAddSequenceData(data);
    if (sequenceId >= 0) {
        SsdStartSequence(sequenceId, volume, fade);
    }
    return sequenceId;
}

/* Adds a sequence as a sound effect, at the effect volume. Returns the sequence id or an error code. */
int SsdAddSeqEffectData(struct SsdMusicData *data)
{
#ifdef XENO_PC
    int sequenceId;

    pc_adding_effect = 1;
    sequenceId = SsdAddSequenceData(data);
    pc_adding_effect = 0;
#else
    int sequenceId = SsdAddSequenceData(data);
#endif
    if (sequenceId >= 0) {
        SsdSequence *sequence = SsdGetSequencePtr(sequenceId);
        sequence->output_volume = SsdWork.effect_volume;
        sequence->is_effect = 1;
        SsdSetMidiDeviceOutputVolume(sequence->device, sequence->output_volume);
    }
    return sequenceId;
}

/*
 * Creates a sequence from music data: copies the data, allocates the work memory,
 * track table and MIDI device, then links the sequence in. Returns the sequence id
 * or an error code.
 */
int SsdAddSequenceData(SsdMusicData *data)
{
    SsdMusicData *source;
    SsdSequence *sequence;
    int sequenceId;
    int size;
    int channels;
    short error = SsdCheckData(data, SSD_MUSIC_DATA_SIGNATURE);

    source = data;
    if (error != 0) {
        SsdErrorProc(error, (int)data);
        return error;
    }
    sequenceId = data->file_id;
    if (SsdGetSequencePtr(sequenceId) != 0) {
        SsdWarringProc(SSD_WARNING_SEQUENCE_EXISTS, sequenceId);
        return SSD_WARNING_SEQUENCE_EXISTS;
    }
    /* Copy the data into memory the sequence owns. */
    size = data->size;
    data = SsdNewPtr(size);
    SsdMemoryCopy(data, source, size);
    size = SsdGetSeqWorkSize(data);
    if (SsdGetMemoryFreeSize() < size) {
        SsdErrorProc(SSD_ERROR_NO_MEMORY, (int)data);
        return SSD_ERROR_NO_MEMORY;
    }
    sequence = SsdNewPtr(sizeof(SsdSequence));
    if (sequence == 0) {
        SsdErrorProc(SSD_ERROR_NO_SEQUENCE_MEMORY, (int)data);
        return SSD_ERROR_NO_SEQUENCE_MEMORY;
    }
    sequence->signature = SSD_MUSIC_SEQUENCE_SIGNATURE;
    sequence->next = 0;
    sequence->data = data;
    sequence->tracks = 0;
    sequence->tracks = SsdNewPtr(data->track_count * sizeof(SsdTrack));
    if (sequence->tracks == 0) {
        SsdErrorProc(SSD_ERROR_NO_TRACK_MEMORY, (int)data);
        SsdDisposeSequenceBuffer(sequence);
        return SSD_ERROR_NO_TRACK_MEMORY;
    }
    channels = data->midi_channel_count;
    if (channels == 0) {
        channels = SsdCheckMidiChannel(sequence);
    }
    sequence->device = SsdNewMidiDevice(channels, SSD_ALLOCATION_SEARCH, &data->settings.voice_range);
    if (sequence->device == 0) {
        SsdErrorProc(SSD_ERROR_NO_MIDI_DEVICE, (int)data);
        SsdDisposeSequenceBuffer(sequence);
        return SSD_ERROR_NO_MIDI_DEVICE;
    }
    SsdSetDataAddress(sequence);
    SsdInitSequence(sequence);
    SsdSetSeqReverb(sequence);
    sequence->priority = data->priority;
    sequence->mode = 0;
    sequence->output_volume = SsdWork.sequence_volume;
    sequence->is_effect = 0;
    SsdSetMidiDeviceOutputVolume(sequence->device, sequence->output_volume);
    sequence->stop_callback = 0;
    sequence->signal = 0;
    sequence->unmodeled_c0 = 0;
    SsdLinkSequence(sequence);
#ifdef XENO_PC
    if (!pc_adding_effect && pc_music_added(sequenceId, source))
        SsdPcMuteTracks(sequence);
#endif
    return sequenceId;
}

/* Stops the sequence if it is playing, unlinks it and frees its buffers. */
int SsdDisposeSequence(int sequenceId)
{
    SsdSequence *sequence = SsdGetSequencePtr(sequenceId);
    short error;

    if (sequence == 0) {
        SsdErrorProc(SSD_ERROR_SEQUENCE_NOT_FOUND, sequenceId);
        return SSD_ERROR_SEQUENCE_NOT_FOUND;
    }
    error = SsdCheckData(sequence->data, SSD_MUSIC_DATA_SIGNATURE);
    if (error != 0) {
        SsdErrorProc(error, sequenceId);
        return error;
    }
    if (sequence->flags & SSD_SEQUENCE_PLAYING) {
        SsdStopSequence(sequenceId);
    }
    SsdUnlinkSequence(sequence);
    SsdDisposeSequenceBuffer(sequence);
#ifdef XENO_PC
    pc_music_disposed(sequenceId);
#endif
    return 0;
}

/* Returns sequenceId when that sequence is in the list, else the not-found error code. */
int SsdCheckSequence(int sequenceId)
{
    SsdSequence *sequence = SsdWork.sequences;
    while (sequence != 0) {
        if (sequence->sequence_id == sequenceId) {
            return sequenceId;
        }
        sequence = sequence->next;
    }
    return SSD_ERROR_SEQUENCE_NOT_FOUND;
}

/* Resets a sequence's tracks, then ramps its master volume to volume over fade. */
void SsdStartSequence(int sequenceId, int volume, int fade)
{
    SsdSequence *sequence = SsdGetSequencePtr(sequenceId);
    short error;

    if (sequence == 0) {
        SsdErrorProc(SSD_ERROR_NO_SEQUENCE, 0);
        return;
    }
    if (sequence->flags & SSD_SEQUENCE_PLAYING) {
        SsdStopSequence(sequenceId);
    }
    error = SsdCheckSumMusicData(sequence->data);
    if (error != 0) {
        SsdErrorProc(error, (int)sequence->data);
        return;
    }
    SsdInitSequence(sequence);
    SsdInitMusicTrackRec(sequence);
    sequence->master_volume.current.value = 0;
    sequence->flags |= SSD_SEQUENCE_STOPPED;
    SsdSetSeqMasterVolume(sequenceId, volume, fade);
#ifdef XENO_PC
    pc_music_start(sequenceId);
#endif
}

/* Ramps a sequence's master volume to volume over fade. */
void SsdResumeSequence(int sequenceId, int volume, int fade)
{
    if (SsdGetSequencePtr(sequenceId) == 0) {
        SsdErrorProc(SSD_ERROR_NO_SEQUENCE, 0);
    } else {
        SsdSetSeqMasterVolume(sequenceId, volume, fade);
    }
}

void SsdStopSequence(int sequenceId)
{
    struct SsdSequence *sequence = SsdGetSequencePtr(sequenceId);
    if (sequence == 0) {
        SsdErrorProc(SSD_ERROR_NO_SEQUENCE, 0);
    } else {
        SsdStoppingSequence(sequence);
    }
}

/* Fades a running sequence's master volume to zero over fade. */
void SsdPauseSequence(int sequenceId, int fade)
{
    SsdSequence *sequence = SsdGetSequencePtr(sequenceId);
    if (sequence == 0) {
        SsdErrorProc(SSD_ERROR_NO_SEQUENCE, 0);
    } else if (!(sequence->flags & SSD_SEQUENCE_STOPPED)) {
        SsdSetSeqMasterVolume(sequenceId, 0, fade);
    }
}

/* Resets every track of a sequence to its initial state: timing, gate, note, velocity, volume and pan. */
void SsdInitMusicTrackRec(SsdSequence *sequence)
{
    SsdTrack *track = sequence->tracks;
    int index;
    int *timestamp;
    int initialGateRatio;
    int initialKey;
    int initialVelocity;
    int initialVolume;
    int initialPan;
    int initialLoopDepth;
    SsdGetWSPtrBank(sequence->bank);
    index = 0;
    timestamp = &SsdWork.interrupt_count;
    initialGateRatio = SSD_TRACK_GATE_RATIO_DEFAULT;
    initialKey = SSD_NOTE_MIDDLE_C;
    initialVelocity = SSD_TRACK_MUSIC_VELOCITY_DEFAULT;
    initialVolume = SSD_FIXED_VOLUME_DEFAULT;
    initialPan = SSD_PANPOT_CENTER_FIXED;
    initialLoopDepth = SSD_TRACK_LOOP_NONE;

    do {
        unsigned short flags = track->flags;
        track->timestamp = *timestamp;
        track->effect_id = 0;
        track->priority = 0;
        flags |= SSD_TRACK_ACTIVE | SSD_TRACK_REST | track->attributes;
        track->flags = flags;
        track->control_flags = 0;
        track->bank_id = sequence->bank;
        track->stream = track->begin;
        track->jump = 0;
        track->gate = 0;
        track->gate_ticks = 0;
        track->gate_state = 0;
        track->wait = 0;
        track->delta = 0;
        track->duration = 0;
        track->gate_ratio = initialGateRatio;
        track->octave = initialKey;
        track->note = initialKey;
        track->last_note = initialKey;
        track->velocity.remaining = 0;
        track->velocity.current.value = initialVelocity;
        track->pitch.remaining = 0;
        track->pitch.current.value = 0;
        track->volume.remaining = 0;
        track->volume.current.value = initialVolume;
        track->pan.remaining = 0;
        track->pan.current.value = initialPan;
        track->loop_depth = initialLoopDepth;
        track++;
        index++;
    } while (index < sequence->track_count);
}

/* Returns one more than the highest MIDI channel that a track chunk uses. */
int SsdCheckMidiChannel(SsdSequence *sequence)
{
    int scanning = 1;
    int highestChannel = 0;
    SsdMusicChunk *chunk = sequence->data->chunks;

    do {
        if (chunk->type != SSD_CHUNK_END) {
            if (chunk->type == SSD_CHUNK_TRACK) {
                if (highestChannel < chunk->body.track.midi_channel) {
                    highestChannel = chunk->body.track.midi_channel;
                }
            }
        } else {
            scanning = 0;
        }
        chunk = (SsdMusicChunk *)((unsigned char *)chunk + chunk->size);
    } while (scanning);
    return highestChannel + 1;
}

/* Walks the chunks of a sequence's data and records its metadata, patch chunk, and each track's events and channel. */
void SsdSetDataAddress(SsdSequence *sequence)
{
    int scanning = 1;
    int trackIndex = 0;
    SsdMusicChunk *chunk = sequence->data->chunks;
    SsdTrack *track = sequence->tracks;

    do {
        switch (chunk->type) {
        case SSD_CHUNK_METADATA:
            sequence->metadata = (char *)chunk->body.track.parameters;
            break;
        case SSD_CHUNK_TRACK:
            track->index = trackIndex;
            track->begin = chunk->body.track.events;
            track->midi_channel = chunk->body.track.midi_channel;
            track->channel = &sequence->device->channels[chunk->body.track.midi_channel];
            track->attributes = chunk->body.track.attributes;
            trackIndex++;
            track->flags = 0;
            track++;
            break;
        case SSD_CHUNK_PATCH:
            sequence->patch_chunk = chunk;
            break;
        case SSD_CHUNK_END:
            scanning = 0;
            break;
        }
        chunk = (SsdMusicChunk *)((unsigned char *)chunk + chunk->size);
    } while (scanning);
}

/* Returns the work memory a sequence needs: its track table plus a fixed part, or -1 for a bad signature. */
int SsdGetSeqWorkSize(SsdMusicData *data)
{
    if (data->signature != SSD_MUSIC_DATA_SIGNATURE) {
        return -1;
    }
    return data->track_count * sizeof(SsdTrack) + 292;
}
