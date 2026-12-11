/*
 * QTR3 stereo boombox / high quality voice client patch (fork of CS_Patches).
 *
 *  - decodes every incoming voice packet with ISteamUser::DecompressVoice()
 *    at 48000 Hz and mixes everything into ONE 48000 Hz stereo waveOut stream;
 *  - two special "DJ" slots (the two boombox bots) are hard-panned: the left
 *    bot is played in the left ear, the right bot in the right ear, both
 *    scaled by distance/pan computed from the boombox position and the local
 *    view (V_CalcRefdef);
 *  - the server sends (via stufftext / client_cmd):
 *        qtr3_boombox <x> <y> <z> <radius> <slotL> <slotR>
 *        qtr3_boombox off
 *  - the client AGC (NormalizeVoice) is disabled for the DJ slots so the
 *    server side gain actually works and music does not pump;
 *  - human voices keep the original AGC and are played centred.
 */

#include "main.h"
#include "Windows.h"
#include "steam/isteamuser.h"
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cstdarg>
#include <memory>
#include <thread>
#include <chrono>
#include <vector>
#include <deque>
#include <mutex>
#include <atomic>
#include <cmath>
#include <mmsystem.h>
#include "VMT_Hook.h"

extern void PatchLog(const char *fmt, ...);

// build stamp: shown in qtr3_patch.log and qtr3_boombox_status
#define QTR3_BUILD "mono " __DATE__ " " __TIME__

int* MSG_ReadCount = nullptr;
int* MSG_CurrentSize = nullptr;
int* MSG_BadRead = nullptr;
int MSG_SavedReadCount = 0;
sizebuf_t* MSG_Buffer = nullptr;
PEngineMsg pEngineMsgBase;

HL_MSG_ReadByte MSG_ReadByte = nullptr;
HL_MSG_ReadShort MSG_ReadShort = nullptr;
HL_MSG_ReadLong MSG_ReadLong = nullptr;
HL_MSG_ReadFloat MSG_ReadFloat = nullptr;
HL_MSG_ReadString MSG_ReadString = nullptr;
HL_MSG_ReadCoord MSG_ReadCoord = nullptr;
HL_MSG_ReadBuf MSG_ReadBuf = nullptr;

HL_MSG_ReadBitVec3Coord MSG_ReadBitVec3Coord = nullptr;
HL_MSG_ReadBits MSG_ReadBits = nullptr;
HL_MSG_StartBitReading MSG_StartBitReading = nullptr;
HL_MSG_EndBitReading MSG_EndBitReading = nullptr;

void MSG_SaveReadCount() { MSG_SavedReadCount = *MSG_ReadCount; }
void MSG_RestoreReadCount() { *MSG_ReadCount = MSG_SavedReadCount; }

using byte = std::uint8_t;

// ---------------------------------------------------------------------------
// audio output (WinMM, 48 kHz stereo, 16 bit)
// ---------------------------------------------------------------------------

#define AUDIO_RATE      48000
#define AUDIO_CHANNELS  2
#define AUDIO_BLOCK     480                     // 10 ms at 48 kHz
#define AUDIO_BUFFERS   4                       // 40 ms total latency

#define MAX_VOICE_SLOTS 32                      // CS 1.6: 32 client slots
#define MAX_QUEUE       AUDIO_RATE              // 1 s safety limit per slot

static HWAVEOUT g_hWave = nullptr;
static WAVEHDR g_hdr[AUDIO_BUFFERS];
static short g_out[AUDIO_BUFFERS][AUDIO_BLOCK * AUDIO_CHANNELS];
static std::atomic<bool> g_audioRun(false);
static std::atomic<int> g_audioState(0);      // 0 = starting, 1 = ok, -1 = failed

// ---------------------------------------------------------------------------
// cvars
// ---------------------------------------------------------------------------

static cvar_t *voice_scale = nullptr;
static cvar_t *voice_enable = nullptr;
static cvar_t *qtr3_pan = nullptr;          // 0..1 pan strength, default 0.8
static cvar_t *qtr3_volume = nullptr;       // DJ volume multiplier, default 1.0
static cvar_t *qtr3_radius = nullptr;       // fallback falloff radius, default 1000
static cvar_t *qtr3_auto = nullptr;         // 1 = find the box / DJ slots automatically
static cvar_t *qtr3_curve = nullptr;        // 0 = linear amplitude, 1 = uniform dB, 2 = plateau
static cvar_t *qtr3_maxdb = nullptr;        // attenuation at the radius, dB
static cvar_t *qtr3_fade = nullptr;         // fade in/out time, seconds
static cvar_t *qtr3_debug = nullptr;        // 1 = print state changes

// ---------------------------------------------------------------------------
// voice slots
// ---------------------------------------------------------------------------

struct SlotVoice
{
    std::deque<short> pcm;
    std::mutex mtx;
};

static SlotVoice g_slots[MAX_VOICE_SLOTS];
static int g_currentSlot = -1;              // valid only inside svc_voicedata

// ---------------------------------------------------------------------------
// boombox state (updated by the qtr3_boombox client command)
// ---------------------------------------------------------------------------

static std::atomic<bool> g_bBoomBox(false);
static std::atomic<bool> g_boxHadOn(false); // the box was seen at least once
static std::atomic<bool> g_boxCmdSeen(false); // a server command was received at least once

// smooth appearance / disappearance of the boombox
static std::atomic<float> g_fade(0.0f);
static std::atomic<float> g_fadeTarget(0.0f);
static unsigned g_fadeLastTick = 0;
static std::atomic<bool> g_djExplicit(false); // slots came from the server command
static std::atomic<int>  g_djSlotL(-1);
static std::atomic<int>  g_djSlotR(-1);
static float g_box[3] = { 0.0f, 0.0f, 0.0f };
static float g_boxRadius = 1000.0f;

// smoothed per-ear gains of the boombox
static std::atomic<float> g_gainL(1.0f);
static std::atomic<float> g_gainR(1.0f);

// local view (written from V_CalcRefdef)
static float g_viewOrg[3] = { 0.0f, 0.0f, 0.0f };
static float g_viewRight[3] = { 1.0f, 0.0f, 0.0f };

// The two boombox streams are packed with deliberately tiny SteamIDs
// (0x01100001000000xx).  When the server command never arrives (stufftext
// filtered by a client protector), the speakers can still be recognised from
// the 8-byte SteamID header of every voice packet: the lower one is left.
#define FAKE_SID_BASE 0x0110000100000000ULL
#define FAKE_SID_TOP  0x0110000100000100ULL

static unsigned long long g_slotSid[MAX_VOICE_SLOTS];

static bool is_fake_dj_sid(unsigned long long sid)
{
    return sid >= FAKE_SID_BASE && sid < FAKE_SID_TOP;
}

static void auto_note_identity(int slot, const void *pCompressed, uint32 cbCompressed)
{
    if (slot < 0 || slot >= MAX_VOICE_SLOTS || !pCompressed || cbCompressed < 8)
        return;

    unsigned long long sid = 0;
    memcpy(&sid, pCompressed, 8);

    g_slotSid[slot] = is_fake_dj_sid(sid) ? sid : 0;

    if (g_djExplicit.load())
        return;

    int l = -1, r = -1;
    unsigned long long ls = 0, rs = 0;

    for (int s = 0; s < MAX_VOICE_SLOTS; s++)
    {
        unsigned long long v = g_slotSid[s];
        if (!v)
            continue;
        if (l < 0 || v < ls)
        {
            r = l; rs = ls;
            l = s; ls = v;
        }
        else if (r < 0 || v < rs)
        {
            r = s; rs = v;
        }
    }

    if (l >= 0)
    {
        g_djSlotL.store(l);
        g_djSlotR.store(r);     // may be -1: one stream = mono DJ
    }
}

static bool is_dj_slot(int slot)
{
    return slot >= 0 && (slot == g_djSlotL.load() || slot == g_djSlotR.load());
}

static bool debug_on()
{
    return qtr3_debug && qtr3_debug->value != 0;
}

// ---------------------------------------------------------------------------
// client-side AGC for normal players (kept from the original patch)
// ---------------------------------------------------------------------------

#define IDEAL_GAIN      4000.0f     // 10 ^ (72 dB / 20)
#define MAX_SCALE       12.0f       // do not amplify quiet gaps more than this

static void NormalizeVoice(int slotIdx, short *pcm, int nSamples)
{
    static float prevscale[MAX_VOICE_SLOTS] = { 0.0f };

    if (nSamples <= 0)
        return;

    int maxgain = 0;
    for (int i = 0; i < nSamples; i++)
    {
        int s = pcm[i];
        if (s < 0) s = -s;
        if (s > maxgain) maxgain = s;
    }

    if (maxgain == 0)
        return;

    float scale = prevscale[slotIdx];
    float target = ((voice_scale ? voice_scale->value : 1.0f) * IDEAL_GAIN) / (float)maxgain;

    if (target > MAX_SCALE)
        target = scale;

    float inc = (target - scale) / (float)nSamples;
    if (target >= 1.0f)
        inc *= (float)nSamples / (AUDIO_RATE * 2.0f);   // regain over ~2 s

    for (int i = 0; i < nSamples; i++)
    {
        int s = (int)(pcm[i] * scale);
        if (s > 32767) s = 32767;
        if (s < -32768) s = -32768;
        pcm[i] = (short)s;
        scale += inc;
    }

    prevscale[slotIdx] = scale;
}

// ---------------------------------------------------------------------------
// audio mixer thread
// ---------------------------------------------------------------------------

static void AudioThread()
{
    PatchLog("audio: thread start");
    WAVEFORMATEX fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.wFormatTag = WAVE_FORMAT_PCM;
    fmt.nChannels = AUDIO_CHANNELS;
    fmt.nSamplesPerSec = AUDIO_RATE;
    fmt.wBitsPerSample = 16;
    fmt.nBlockAlign = (WORD)(fmt.nChannels * fmt.wBitsPerSample / 8);
    fmt.nAvgBytesPerSec = fmt.nSamplesPerSec * fmt.nBlockAlign;

    MMRESULT mr = waveOutOpen(&g_hWave, WAVE_MAPPER, &fmt, 0, 0, CALLBACK_NULL);
    if (mr != MMSYSERR_NOERROR)
    {
        // no usable stereo device: leave the stock voice path untouched
        g_audioState.store(-1);
        PatchLog("audio: waveOutOpen failed %u", (unsigned)mr);
        if (qtr3_debug)
            g_Engine.Con_Printf("[qtr3] waveOutOpen failed: %u (stock voice kept)\n", (unsigned)mr);
        g_hWave = nullptr;
        return;
    }

    g_audioState.store(1);
    PatchLog("audio: waveOut 48k stereo opened");

    for (int i = 0; i < AUDIO_BUFFERS; i++)
    {
        memset(&g_hdr[i], 0, sizeof(WAVEHDR));
        g_hdr[i].lpData = (LPSTR)g_out[i];
        g_hdr[i].dwBufferLength = sizeof(g_out[i]);
        waveOutPrepareHeader(g_hWave, &g_hdr[i], sizeof(WAVEHDR));
    }

    int cur = 0;

    while (g_audioRun.load())
    {
        WAVEHDR &h = g_hdr[cur];

        while (g_audioRun.load() && (h.dwFlags & WHDR_INQUEUE))
            Sleep(1);

        if (!g_audioRun.load())
            break;

        float gl = g_gainL.load();
        float gr = g_gainR.load();
        float master = (voice_scale ? voice_scale->value : 1.0f);
        if (voice_enable && !voice_enable->value)
            master = 0.0f;

        static int mix[AUDIO_BLOCK * AUDIO_CHANNELS];
        memset(mix, 0, sizeof(mix));

        const bool boom = g_bBoomBox.load();
        const int djL = g_djSlotL.load();
        const int djR = g_djSlotR.load();
        // one stream (second slot -1, or both the same) = mono DJ, both ears
        const bool monoDj = (djL < 0 || djR < 0 || djL == djR);
        const float fade = g_fade.load();

        bool djConsumed = false;

        float djvol = qtr3_volume ? qtr3_volume->value : 1.0f;
        if (djvol < 0.0f) djvol = 0.0f;
        if (djvol > 2.0f) djvol = 2.0f;

        for (int s = 0; s < MAX_VOICE_SLOTS; s++)
        {
            SlotVoice &v = g_slots[s];

            {
                std::lock_guard<std::mutex> lk(v.mtx);
                if (v.pcm.empty())
                    continue;

                const bool dj = (s == djL || s == djR);
                const bool djLeft = dj && (s == djL);

                // The boombox is gone: swallow whatever the bots still send.
                // Before any box was ever seen keep the legacy centred sound
                // (e.g. on servers/maps without the boombox plugin).
                if (dj && !boom && g_boxHadOn.load())
                {
                    v.pcm.clear();
                    continue;
                }

                if (boom && dj)
                {
                    djConsumed = true;

                    if (monoDj)
                    {
                        // single reactor stream: same signal in both ears,
                        // the patch makes the L/R level difference
                        const float glv = gl * master * djvol * fade;
                        const float grv = gr * master * djvol * fade;
                        for (int i = 0; i < AUDIO_BLOCK; i++)
                        {
                            short smp = 0;
                            if (!v.pcm.empty()) { smp = v.pcm.front(); v.pcm.pop_front(); }
                            mix[i * 2 + 0] += (int)(smp * glv);
                            mix[i * 2 + 1] += (int)(smp * grv);
                        }
                    }
                    else
                    {
                        // two streams: left bot -> left ear, right bot -> right ear
                        const float gain = (djLeft ? gl : gr) * master * djvol * fade;
                        if (djLeft)
                        {
                            for (int i = 0; i < AUDIO_BLOCK; i++)
                            {
                                short smp = 0;
                                if (!v.pcm.empty()) { smp = v.pcm.front(); v.pcm.pop_front(); }
                                mix[i * 2 + 0] += (int)(smp * gain);
                            }
                        }
                        else
                        {
                            for (int i = 0; i < AUDIO_BLOCK; i++)
                            {
                                short smp = 0;
                                if (!v.pcm.empty()) { smp = v.pcm.front(); v.pcm.pop_front(); }
                                mix[i * 2 + 1] += (int)(smp * gain);
                            }
                        }
                    }
                }
                else
                {
                    // normal player (or a DJ before the box was located): centred

                    for (int i = 0; i < AUDIO_BLOCK; i++)
                    {
                        short smp = 0;
                        if (!v.pcm.empty()) { smp = v.pcm.front(); v.pcm.pop_front(); }
                        int val = (int)(smp * master);
                        mix[i * 2 + 0] += val;
                        mix[i * 2 + 1] += val;
                    }
                }
            }
        }

        // The stream can be paused (dj_toggle) while the box still exists:
        // after ~0.4 s of silence arm the fade so the music fades back in when
        // it resumes.  Never do this while an intentional fade-out is running.
        if (boom)
        {
            static int djSilentBlocks = 0;
            if (djConsumed)
                djSilentBlocks = 0;
            else if (djSilentBlocks < 1000)
                djSilentBlocks++;

            if (djSilentBlocks > 40 && g_fadeTarget.load() > 0.5f)
                g_fade.store(0.0f);
        }

        short *dst = g_out[cur];
        for (int i = 0; i < AUDIO_BLOCK * AUDIO_CHANNELS; i++)
        {
            int val = mix[i];
            if (val > 32767) val = 32767;
            if (val < -32768) val = -32768;
            dst[i] = (short)val;
        }

        h.dwBufferLength = sizeof(g_out[cur]);
        h.dwFlags &= ~WHDR_DONE;

        if (waveOutWrite(g_hWave, &h, sizeof(WAVEHDR)) != MMSYSERR_NOERROR)
        {
            Sleep(5);
            continue;
        }

        cur = (cur + 1) % AUDIO_BUFFERS;
    }

    waveOutReset(g_hWave);
    for (int i = 0; i < AUDIO_BUFFERS; i++)
        waveOutUnprepareHeader(g_hWave, &g_hdr[i], sizeof(WAVEHDR));
    waveOutClose(g_hWave);
    g_hWave = nullptr;
}

// ---------------------------------------------------------------------------
// boombox gains from the local view
// ---------------------------------------------------------------------------

// Fallback: the boombox is a normal networked entity, so its origin can be
// read straight from the client entity list.  Used when the server command is
// blocked (ExtraMirror and friends) or has not arrived yet.
static int g_boxEntIndex = 0;
static float g_lastBoxScan = -100.0f;

static void EntityBoxUpdate(ref_params_t *pp)
{
    if (!qtr3_auto || qtr3_auto->value == 0 || !pp)
        return;
    if (g_boxCmdSeen.load())
        return;
    if (!g_Engine.GetEntityByIndex)
        return;

    if (g_boxEntIndex > 0)
    {
        cl_entity_t *e = g_Engine.GetEntityByIndex(g_boxEntIndex);
        if (e && e->model && e->model->name[0] && strstr(e->model->name, "qtr3_boombox"))
        {
            g_box[0] = e->origin[0];
            g_box[1] = e->origin[1];
            g_box[2] = e->origin[2];
            if (!g_bBoomBox.load())
            {
                g_boxRadius = qtr3_radius ? qtr3_radius->value : 1000.0f;
                g_bBoomBox.store(true);
                g_boxHadOn.store(true);
                g_fadeTarget.store(1.0f);
                if (debug_on())
                    g_Engine.Con_Printf("[qtr3] boombox entity %d at %.1f %.1f %.1f\n",
                        g_boxEntIndex, g_box[0], g_box[1], g_box[2]);
            }
            return;
        }
        g_boxEntIndex = 0;
    }

    // rescan twice a second at most
    if (pp->time - g_lastBoxScan < 0.5f)
        return;
    g_lastBoxScan = pp->time;

    int maxe = pp->max_entities;
    if (maxe < 2 || maxe > 4096)  // do not guess: an out of range index could read OOB
        return;

    for (int i = 1; i < maxe; i++)
    {
        cl_entity_t *e = g_Engine.GetEntityByIndex(i);
        if (!e || !e->model || !e->model->name[0])
            continue;
        if (!strstr(e->model->name, "qtr3_boombox"))
            continue;

        g_boxEntIndex = i;
        g_box[0] = e->origin[0];
        g_box[1] = e->origin[1];
        g_box[2] = e->origin[2];
        g_boxRadius = qtr3_radius ? qtr3_radius->value : 1000.0f;
        g_bBoomBox.store(true);
        g_boxHadOn.store(true);
        g_fadeTarget.store(1.0f);
        if (debug_on())
            g_Engine.Con_Printf("[qtr3] boombox entity %d at %.1f %.1f %.1f\n",
                i, g_box[0], g_box[1], g_box[2]);
        return;
    }
}

static void FadeTick()
{
    unsigned now = (unsigned)GetTickCount();
    if (g_fadeLastTick == 0)
        g_fadeLastTick = now;

    unsigned diff = now - g_fadeLastTick;   // wrap-safe
    g_fadeLastTick = now;
    if (diff > 100)                         // do not jump after a stall/alt-tab
        diff = 100;

    float ft = qtr3_fade ? qtr3_fade->value : 0.7f;
    if (ft < 0.05f) ft = 0.05f;
    if (ft > 5.0f) ft = 5.0f;

    float cur = g_fade.load();
    float target = g_fadeTarget.load();
    float step = (diff / 1000.0f) / ft;

    if (cur < target)
    {
        cur += step;
        if (cur > target) cur = target;
    }
    else if (cur > target)
    {
        cur -= step;
        if (cur < target) cur = target;
    }

    g_fade.store(cur);
}

// att = 1 - d/R (old) is linear in *amplitude*, so in dB it is flat near the
// box and dives at the end.  Modes 1/2 fade linearly in dB instead.
static float DistanceGain(float dist)
{
    float radius = g_boxRadius > 1.0f ? g_boxRadius : 1.0f;
    float d01 = dist / radius;
    if (d01 < 0.0f) d01 = 0.0f;

    int mode = qtr3_curve ? (int)(qtr3_curve->value + 0.5f) : 2;

    if (mode <= 0)
    {
        float att = 1.0f - d01;
        return att < 0.0f ? 0.0f : att;
    }

    float maxdb = qtr3_maxdb ? qtr3_maxdb->value : 64.0f;
    if (maxdb < 0.0f) maxdb = 0.0f;
    if (maxdb > 100.0f) maxdb = 100.0f;

    // mode 1: equal dB per unit distance; mode 2: plateau near the box
    float p = (mode == 1) ? 1.0f : 1.5f;
    float db = -maxdb * powf(d01, p);
    if (db < -80.0f)
        return 0.0f;    // far below anything audible

    return powf(10.0f, db / 20.0f);
}

static void UpdateBoomBoxGains()
{
    FadeTick();

    if (!g_bBoomBox.load())
        return;

    float dx = g_box[0] - g_viewOrg[0];
    float dy = g_box[1] - g_viewOrg[1];
    float dz = g_box[2] - g_viewOrg[2];
    float dist = sqrtf(dx * dx + dy * dy + dz * dz);

    float att = DistanceGain(dist);

    float side = 0.0f;
    if (dist > 1.0f)
    {
        side = (dx * g_viewRight[0] + dy * g_viewRight[1] + dz * g_viewRight[2]) / dist;
        if (side < -1.0f) side = -1.0f;
        if (side > 1.0f) side = 1.0f;
    }

    float pan = qtr3_pan ? qtr3_pan->value : 0.8f;
    if (pan < 0.0f) pan = 0.0f;
    if (pan > 1.0f) pan = 1.0f;

    float gl = att * (1.0f - side * pan);
    float gr = att * (1.0f + side * pan);
    if (gl < 0.0f) gl = 0.0f;
    if (gr < 0.0f) gr = 0.0f;
    if (gl > 1.0f) gl = 1.0f;
    if (gr > 1.0f) gr = 1.0f;

    // small smoothing so turning does not zipper
    gl = g_gainL.load() + (gl - g_gainL.load()) * 0.25f;
    gr = g_gainR.load() + (gr - g_gainR.load()) * 0.25f;
    g_gainL.store(gl);
    g_gainR.store(gr);

    // the fade-out of a removed boombox has finished
    if (g_fadeTarget.load() <= 0.0f && g_fade.load() <= 0.0f)
        g_bBoomBox.store(false);
}

static void CmdBoomBox();
static void CmdBoomBoxStatus();

// Commands and cvars must be registered on the game thread; doing it from
// the worker thread races with the engine/console init and crashes.
static bool g_mainInitDone = false;

static void MainThreadInit()
{
    if (g_mainInitDone)
        return;
    g_mainInitDone = true;

    PatchLog("main: registering client commands/cvars");
    g_Engine.pfnAddCommand("qtr3_boombox", CmdBoomBox);
    g_Engine.pfnAddCommand("qtr3_boombox_status", CmdBoomBoxStatus);
    qtr3_pan = g_Engine.pfnRegisterVariable("qtr3_boombox_pan", "0.8", 0);
    qtr3_volume = g_Engine.pfnRegisterVariable("qtr3_boombox_volume", "0.20", 0);
    qtr3_radius = g_Engine.pfnRegisterVariable("qtr3_boombox_radius", "1000", 0);
    qtr3_auto = g_Engine.pfnRegisterVariable("qtr3_boombox_auto", "1", 0);
    qtr3_curve = g_Engine.pfnRegisterVariable("qtr3_boombox_curve", "2", 0);
    qtr3_maxdb = g_Engine.pfnRegisterVariable("qtr3_boombox_maxdb", "64", 0);
    qtr3_fade = g_Engine.pfnRegisterVariable("qtr3_boombox_fade", "0.7", 0);
    qtr3_debug = g_Engine.pfnRegisterVariable("qtr3_boombox_debug", "0", 0);
    PatchLog("main: commands/cvars ready");
}

static void (*OrigVCalcRefdef)(ref_params_t*) = nullptr;

static void HookVCalcRefdef(ref_params_t *pp)
{
    MainThreadInit();

    if (OrigVCalcRefdef)
        OrigVCalcRefdef(pp);

    if (!pp)
        return;

    {
        static int refdefCalls = 0;
        if (refdefCalls < 3)
            PatchLog("refdef call %d view=(%.0f %.0f %.0f)", ++refdefCalls,
                pp->vieworg[0], pp->vieworg[1], pp->vieworg[2]);
    }

    g_viewOrg[0] = pp->vieworg[0];
    g_viewOrg[1] = pp->vieworg[1];
    g_viewOrg[2] = pp->vieworg[2];

    g_viewRight[0] = pp->right[0];
    g_viewRight[1] = pp->right[1];
    g_viewRight[2] = pp->right[2];

    EntityBoxUpdate(pp);
    UpdateBoomBoxGains();
}

// ---------------------------------------------------------------------------
// qtr3_boombox client command
// ---------------------------------------------------------------------------

static void CmdBoomBox()
{
    int argc = g_Engine.Cmd_Argc();
    const char *a1 = argc > 1 ? g_Engine.Cmd_Argv(1) : nullptr;

    if (!a1 || !a1[0])
    {
        g_Engine.Con_Printf("usage: qtr3_boombox <x> <y> <z> <radius> <slotL> <slotR> | off\n");
        return;
    }

    if (!stricmp(a1, "off"))
    {
        // fade out instead of cutting; the mixer mutes once the fade is done
        g_boxCmdSeen.store(true);
        g_fadeTarget.store(0.0f);
        if (debug_on())
            g_Engine.Con_Printf("[qtr3] boombox off (fading out)\n");
        return;
    }

    if (argc < 7)
    {
        g_Engine.Con_Printf("usage: qtr3_boombox <x> <y> <z> <radius> <slotL> <slotR> | off\n");
        return;
    }

    float x = (float)atof(g_Engine.Cmd_Argv(1));
    float y = (float)atof(g_Engine.Cmd_Argv(2));
    float z = (float)atof(g_Engine.Cmd_Argv(3));
    float radius = (float)atof(g_Engine.Cmd_Argv(4));
    int slotL = atoi(g_Engine.Cmd_Argv(5));
    int slotR = atoi(g_Engine.Cmd_Argv(6));

    if (radius < 1.0f)
        radius = 1000.0f;
    PatchLog("cmd qtr3_boombox %.1f %.1f %.1f r=%.0f L=%d R=%d", x, y, z, radius, slotL, slotR);
    if (slotL < 0 || slotL >= MAX_VOICE_SLOTS) slotL = -1;
    if (slotR < 0 || slotR >= MAX_VOICE_SLOTS) slotR = -1;

    g_box[0] = x;
    g_box[1] = y;
    g_box[2] = z;
    g_boxRadius = radius;
    if (slotL >= 0 || slotR >= 0)
    {
        g_djSlotL.store(slotL);
        g_djSlotR.store(slotR);
        g_djExplicit.store(true);
    }
    g_bBoomBox.store(true);
    g_boxHadOn.store(true);
    g_boxCmdSeen.store(true);
    g_fadeTarget.store(1.0f);

    UpdateBoomBoxGains();

    if (debug_on())
        g_Engine.Con_Printf("[qtr3] boombox %.1f %.1f %.1f r=%.0f L=%d R=%d\n",
            x, y, z, radius, slotL, slotR);
}

static void CmdBoomBoxStatus()
{
    g_Engine.Con_Printf("[qtr3] build=%s boombox=%s pos=%.1f %.1f %.1f r=%.0f slots=%d/%d gains=%.2f/%.2f fade=%.2f pan=%.2f vol=%.2f auto=%d curve=%d maxdb=%.0f fade_t=%.2f\n",
        QTR3_BUILD,
        g_bBoomBox.load() ? "on" : "off",
        g_box[0], g_box[1], g_box[2], g_boxRadius,
        g_djSlotL.load(), g_djSlotR.load(),
        g_gainL.load(), g_gainR.load(), g_fade.load(),
        qtr3_pan ? qtr3_pan->value : 0.8f,
        qtr3_volume ? qtr3_volume->value : 0.20f,
        qtr3_auto ? (int)qtr3_auto->value : 1,
        qtr3_curve ? (int)(qtr3_curve->value + 0.5f) : 2,
        qtr3_maxdb ? qtr3_maxdb->value : 64.0f,
        qtr3_fade ? qtr3_fade->value : 0.7f);
}

// ---------------------------------------------------------------------------
// voice data hooks
// ---------------------------------------------------------------------------

static char dBuffer[900000];

typedef EVoiceResult (__attribute__((fastcall)) *pfnDecompressVoice)(ISteamUser*, int, const void*, uint32, void*, uint32, uint32*, uint32);
static pfnDecompressVoice DecompressVoiceOrig = nullptr;

static EVoiceResult __attribute__((fastcall)) DecompressVoice_Hook(ISteamUser *self, int, const void *pCompressed,
    uint32 cbCompressed, void *pDestBuffer, uint32 cbDestBufferSize, uint32 *nBytesWritten, uint32 nDesiredSampleRate)
{
    const bool enabled = !voice_enable || voice_enable->value != 0;

    // if the stereo device could not be opened, do not break normal voice
    if (g_audioState.load() < 0)
    {
        if (DecompressVoiceOrig)
            return DecompressVoiceOrig(self, 0, pCompressed, cbCompressed, pDestBuffer, cbDestBufferSize, nBytesWritten, nDesiredSampleRate);
        return k_EVoiceResultNotInitialized;
    }

    if (!enabled || !DecompressVoiceOrig)
    {
        if (DecompressVoiceOrig)
            return DecompressVoiceOrig(self, 0, pCompressed, cbCompressed, pDestBuffer, cbDestBufferSize, nBytesWritten, nDesiredSampleRate);
        return k_EVoiceResultNotInitialized;
    }

    // always decode at 48 kHz, whatever the engine asked for
    size_t written = 0;
    EVoiceResult ret = DecompressVoiceOrig(self, 0, pCompressed, cbCompressed, dBuffer, sizeof(dBuffer), &written, AUDIO_RATE);

    const int slot = g_currentSlot;

    if (slot >= 0 && slot < MAX_VOICE_SLOTS)
        auto_note_identity(slot, pCompressed, cbCompressed);

    {
        static int decCalls = 0;
        if (decCalls < 8)
            PatchLog("decompress %d slot=%d cb=%u ret=%d written=%u",
                ++decCalls, slot, (unsigned)cbCompressed, (int)ret, (unsigned)written);
    }

    if (ret == k_EVoiceResultOK && written >= sizeof(short) && slot >= 0 && slot < MAX_VOICE_SLOTS)
    {
        short *pcm = (short *)dBuffer;
        int nSamples = (int)(written / sizeof(short));

        if (!is_dj_slot(slot))
            NormalizeVoice(slot, pcm, nSamples);

        SlotVoice &v = g_slots[slot];
        std::lock_guard<std::mutex> lk(v.mtx);

        for (int i = 0; i < nSamples; i++)
        {
            if (v.pcm.size() >= (size_t)MAX_QUEUE)
                v.pcm.pop_front();
            v.pcm.push_back(pcm[i]);
        }
    }

    // the engine must never play its own (mono, 22 kHz) copy
    uint32 n = cbDestBufferSize ? cbDestBufferSize - 1 : 0;
    if (pDestBuffer && n)
        memset(pDestBuffer, 0, n);
    if (nBytesWritten)
        *nBytesWritten = n;

    return k_EVoiceResultOK;
}

static pfnEngineMessage pSVC_VoiceData = nullptr;

static void SVC_VoiceData()
{
    MSG_SaveReadCount();
    int slot = MSG_ReadByte();
    MSG_RestoreReadCount();

    g_currentSlot = -1;
    if (slot >= 0 && slot < MAX_VOICE_SLOTS)
        g_currentSlot = slot;

    {
        static int svcCalls = 0;
        if (svcCalls < 5)
            PatchLog("svc_voicedata %d slot=%d", ++svcCalls, slot);
    }

    if (pSVC_VoiceData)
        pSVC_VoiceData();

    g_currentSlot = -1;
}

// ---------------------------------------------------------------------------
// init
// ---------------------------------------------------------------------------

void VoicePatch()
{
    HMODULE hSteamAPI = nullptr;
    while (true)
    {
        hSteamAPI = GetModuleHandleA("steam_api.dll");
        if (hSteamAPI)
            break;
        Sleep(500);
    }

    if (!hSteamAPI)
        return;

    using TSteamUser = ISteamUser* (*)();
    TSteamUser pfnSteamUser = (TSteamUser)GetProcAddress(hSteamAPI, "SteamUser");
    if (!pfnSteamUser)
        return;

    ISteamUser *pSteamUser = pfnSteamUser();
    if (!pSteamUser)
        return;

    PatchLog("voice: build %s", QTR3_BUILD);
    PatchLog("voice: steam_api ok, hooking svc_voicedata");

    // hook svc_voicedata (needs the message table)
    pEngineMsgBase = (PEngineMsg)offset.FindSVCMessages();
    pSVC_VoiceData = HookEngineMsg("svc_voicedata", SVC_VoiceData);
    PatchLog("voice: svc_voicedata hooked (base=%p orig=%p)", pEngineMsgBase, (void *)pSVC_VoiceData);

    voice_scale = g_Engine.pfnGetCvarPointer("voice_scale");
    voice_enable = g_Engine.pfnGetCvarPointer("voice_enable");

    static VMTHook hooker((void *)pSteamUser);
    DecompressVoiceOrig = hooker.GetOriginalFunction<pfnDecompressVoice>(11);
    hooker.HookFunction((void *)(pfnDecompressVoice)DecompressVoice_Hook, 11);
    PatchLog("voice: DecompressVoice hooked orig=%p", (void *)DecompressVoiceOrig);

    // local view for the stereo pan
    OrigVCalcRefdef = g_Client.V_CalcRefdef;
    if (g_pClient && OrigVCalcRefdef)
        g_pClient->V_CalcRefdef = HookVCalcRefdef;
    PatchLog("voice: view hook orig=%p client=%p", (void *)OrigVCalcRefdef, (void *)g_pClient);

    g_audioRun.store(true);
    std::thread(AudioThread).detach();
    PatchLog("voice: audio thread started");
}
