// widescreen-aja: the part of Widescreen that talks to AJA cards (KONA, Io, T-TAP, Corvid). A card is not a display:
// its pictures go to it through the driver AJA installs with "AJA Desktop Software". The app runs this program:
//
//   widescreen-aja list
//       prints the cards that can play out, as JSON, on one line:
//       [{"key","name","model","modes":[{"id","name","w","h","fps","interlaced"}]}]
//   widescreen-aja out <card key> <mode id>
//       takes the card for itself, plays out the pictures it reads on its input, one after another, each W x H x 4
//       bytes in B,G,R,A order (W and H of the mode), and gives the card back when its input ends. It prints
//       "ready W H" once the card plays (black), or "error <why>" and ends with 1.
//
// Only those lines go to stdout; everything else goes to stderr. The key of a card is made from its name exactly as
// the helper for Blackmagic cards makes it (keyOf), so the app treats both alike.
//
// The interfaces are those of libajantv2, AJA's open-source NTV2 SDK (MIT licence), at the tag CMakeLists.txt names.
// The setup follows AJA's own demos (demos/ntv2player, demos/ntv2outputtestpattern, demos/ntv2player4k): the card is
// owned with AcquireStreamForApplication and the OEM task mode, FrameStore 1 holds 8-bit RGB with alpha
// (NTV2_FBF_ARGB, which lies in memory as B,G,R,A: see ConvertUnpacked10BitYCbCrToPixelFormat in ntv2utils.cpp, which
// writes that format as RGBAlphaPixel {Blue, Green, Red, Alpha}), and colour converter 1 turns it into YCbCr
// (BT.709, full-range RGB to video levels) for every SDI output that carries the format, and for HDMI.
// Pictures are double-buffered: the next one is written into the frame that is not on air, then the frame store is
// switched to it at the next frame boundary. A picture that comes in while another is still waiting replaces it.
//
// Built on GitHub's machines (.github/workflows/aja.yml): Windows x64 (MSVC, static C runtime) and macOS universal.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "ntv2card.h"
#include "ntv2devicescanner.h"
#include "ntv2formatdescriptor.h"
#include "ntv2signalrouter.h"
#include "ntv2utils.h"
#include "ajabase/system/process.h"
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <cerrno>
#include <unistd.h>
#endif

static const ULWord kAppSignature = NTV2_FOURCC('W', 'S', 'C', 'R');
static const NTV2Channel kCh = NTV2_CHANNEL1;

// ---------------------------------------------------------------------------------------------------- stdout lines

static int gOut = 1;   // the real stdout; fd 1 itself is pointed at stderr, so nothing the SDK prints can reach it

static void keepStdoutForProtocol()
{
    fflush(stdout);
#ifdef _WIN32
    _setmode(0, _O_BINARY);                 // frames are binary: no CR/LF or Ctrl-Z handling on the input
    int fd = _dup(1);
    if (fd >= 0) { gOut = fd; _setmode(gOut, _O_BINARY); _dup2(2, 1); }
#else
    signal(SIGPIPE, SIG_IGN);
    int fd = dup(1);
    if (fd >= 0) { gOut = fd; dup2(2, 1); }
#endif
}

static void say(const std::string& line)
{
    std::string s = line + "\n";
    const char* p = s.data();
    size_t n = s.size();
    while (n > 0) {
#ifdef _WIN32
        int w = _write(gOut, p, (unsigned)n);
#else
        ssize_t w = write(gOut, p, n);
        if (w < 0 && errno == EINTR) continue;
#endif
        if (w <= 0) return;
        p += w; n -= (size_t)w;
    }
}

static bool readAll(unsigned char* p, size_t n)
{
    while (n > 0) {
#ifdef _WIN32
        int r = _read(0, p, (unsigned)(n > (1u << 24) ? (1u << 24) : n));
#else
        ssize_t r = read(0, p, n);
        if (r < 0 && errno == EINTR) continue;
#endif
        if (r <= 0) return false;
        p += r; n -= (size_t)r;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------------- names, JSON

static std::string keyOf(const std::string& name)
{
    std::string k;
    for (unsigned char c : name) if (c < 128 && std::isalnum(c)) k += (char)c;
    return k.empty() ? "Card" : k;
}

static std::string quote(const std::string& s)
{
    std::string o = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
        else if (c < 32) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += (char)c;
    }
    return o + "\"";
}

// ---------------------------------------------------------------------------------------------------- the modes

// wire: what one SDI connector must carry: 0 = HD (1.5G), 1 = 3G (level A), 2 = 6G/12G (one-wire 4K)
struct Mode { const char* id; const char* name; NTV2VideoFormat vf; int w, h, num, den; bool interlaced; int wire; };

static const Mode kModes[] = {
    { "720p2398",  "720p23.98",  NTV2_FORMAT_720p_2398,       1280,  720, 24000, 1001, false, 0 },
    { "720p25",    "720p25",     NTV2_FORMAT_720p_2500,       1280,  720,    25,    1, false, 0 },
    { "720p50",    "720p50",     NTV2_FORMAT_720p_5000,       1280,  720,    50,    1, false, 0 },
    { "720p5994",  "720p59.94",  NTV2_FORMAT_720p_5994,       1280,  720, 60000, 1001, false, 0 },
    { "720p60",    "720p60",     NTV2_FORMAT_720p_6000,       1280,  720,    60,    1, false, 0 },
    { "1080i50",   "1080i50",    NTV2_FORMAT_1080i_5000,      1920, 1080,    25,    1, true,  0 },
    { "1080i5994", "1080i59.94", NTV2_FORMAT_1080i_5994,      1920, 1080, 30000, 1001, true,  0 },
    { "1080i60",   "1080i60",    NTV2_FORMAT_1080i_6000,      1920, 1080,    30,    1, true,  0 },
    { "1080p2398", "1080p23.98", NTV2_FORMAT_1080p_2398,      1920, 1080, 24000, 1001, false, 0 },
    { "1080p24",   "1080p24",    NTV2_FORMAT_1080p_2400,      1920, 1080,    24,    1, false, 0 },
    { "1080p25",   "1080p25",    NTV2_FORMAT_1080p_2500,      1920, 1080,    25,    1, false, 0 },
    { "1080p2997", "1080p29.97", NTV2_FORMAT_1080p_2997,      1920, 1080, 30000, 1001, false, 0 },
    { "1080p30",   "1080p30",    NTV2_FORMAT_1080p_3000,      1920, 1080,    30,    1, false, 0 },
    { "1080p50",   "1080p50",    NTV2_FORMAT_1080p_5000_A,    1920, 1080,    50,    1, false, 1 },
    { "1080p5994", "1080p59.94", NTV2_FORMAT_1080p_5994_A,    1920, 1080, 60000, 1001, false, 1 },
    { "1080p60",   "1080p60",    NTV2_FORMAT_1080p_6000_A,    1920, 1080,    60,    1, false, 1 },
    { "2kp2398",   "2K DCI 23.98", NTV2_FORMAT_1080p_2K_2398, 2048, 1080, 24000, 1001, false, 0 },
    { "2kp24",     "2K DCI 24",  NTV2_FORMAT_1080p_2K_2400,   2048, 1080,    24,    1, false, 0 },
    { "2kp25",     "2K DCI 25",  NTV2_FORMAT_1080p_2K_2500,   2048, 1080,    25,    1, false, 0 },
    { "2kp2997",   "2K DCI 29.97", NTV2_FORMAT_1080p_2K_2997, 2048, 1080, 30000, 1001, false, 0 },
    { "2kp30",     "2K DCI 30",  NTV2_FORMAT_1080p_2K_3000,   2048, 1080,    30,    1, false, 0 },
    { "2kp50",     "2K DCI 50",  NTV2_FORMAT_1080p_2K_5000_A, 2048, 1080,    50,    1, false, 1 },
    { "2kp5994",   "2K DCI 59.94", NTV2_FORMAT_1080p_2K_5994_A, 2048, 1080, 60000, 1001, false, 1 },
    { "2kp60",     "2K DCI 60",  NTV2_FORMAT_1080p_2K_6000_A, 2048, 1080,    60,    1, false, 1 },
    { "2160p2398", "2160p23.98", NTV2_FORMAT_3840x2160p_2398, 3840, 2160, 24000, 1001, false, 2 },
    { "2160p24",   "2160p24",    NTV2_FORMAT_3840x2160p_2400, 3840, 2160,    24,    1, false, 2 },
    { "2160p25",   "2160p25",    NTV2_FORMAT_3840x2160p_2500, 3840, 2160,    25,    1, false, 2 },
    { "2160p2997", "2160p29.97", NTV2_FORMAT_3840x2160p_2997, 3840, 2160, 30000, 1001, false, 2 },
    { "2160p30",   "2160p30",    NTV2_FORMAT_3840x2160p_3000, 3840, 2160,    30,    1, false, 2 },
    { "2160p50",   "2160p50",    NTV2_FORMAT_3840x2160p_5000, 3840, 2160,    50,    1, false, 2 },
    { "2160p5994", "2160p59.94", NTV2_FORMAT_3840x2160p_5994, 3840, 2160, 60000, 1001, false, 2 },
    { "2160p60",   "2160p60",    NTV2_FORMAT_3840x2160p_6000, 3840, 2160,    60,    1, false, 2 },
    { "4kp2398",   "4K DCI 23.98", NTV2_FORMAT_4096x2160p_2398, 4096, 2160, 24000, 1001, false, 2 },
    { "4kp24",     "4K DCI 24",  NTV2_FORMAT_4096x2160p_2400, 4096, 2160,    24,    1, false, 2 },
    { "4kp25",     "4K DCI 25",  NTV2_FORMAT_4096x2160p_2500, 4096, 2160,    25,    1, false, 2 },
    { "4kp2997",   "4K DCI 29.97", NTV2_FORMAT_4096x2160p_2997, 4096, 2160, 30000, 1001, false, 2 },
    { "4kp30",     "4K DCI 30",  NTV2_FORMAT_4096x2160p_3000, 4096, 2160,    30,    1, false, 2 },
    { "4kp50",     "4K DCI 50",  NTV2_FORMAT_4096x2160p_5000, 4096, 2160,    50,    1, false, 2 },
    { "4kp5994",   "4K DCI 59.94", NTV2_FORMAT_4096x2160p_5994, 4096, 2160, 60000, 1001, false, 2 },
    { "4kp60",     "4K DCI 60",  NTV2_FORMAT_4096x2160p_6000, 4096, 2160,    60,    1, false, 2 },
};

// ---------------------------------------------------------------------------------------------------- the cards

/** The video outputs of a card: the SDI connectors that carry HD, 3G and 12G (zero-based), and the HDMI outputs. */
struct Outputs { std::vector<UWord> sdi[3]; UWord hdmi = 0; };

static Outputs outputsOf(CNTV2Card& card)
{
    DeviceCapabilities& f = card.features();
    Outputs o;
    const UWord n = f.GetNumVideoOutputs();
    for (UWord i = 0; i < n && i < 8; i++) {
        const bool g12 = f.CanDoWidget(NTV2WidgetType_SDIOut12G, i);
        const bool g3 = g12 || f.CanDoWidget(NTV2WidgetType_SDIOut3G, i) || (i == 4 && f.CanDoWidget(NTV2_WgtSDIMonOut1));
        o.sdi[0].push_back(i);
        if (g3) o.sdi[1].push_back(i);
        if (g12) o.sdi[2].push_back(i);
    }
    o.hdmi = f.GetNumHDMIVideoOutputs();
    return o;
}

static bool canPlay(CNTV2Card& card, const Outputs& o, const Mode& m)
{
    if (!card.features().CanDoVideoFormat(m.vf)) return false;
    if (m.wire == 2) return card.features().CanDo12gRouting() && !o.sdi[2].empty();   // 4K on one wire only, no quad-link
    return !o.sdi[m.wire].empty() || o.hdmi > 0;
}

/** Why this card cannot be used here, or "" when it can. */
static std::string unusable(CNTV2Card& card)
{
    DeviceCapabilities& f = card.features();
    if (!card.IsDeviceReady(false)) return "is not ready (it may still be starting)";
    if (!f.CanDoPlayback()) return "can only capture";
    if (f.CanDoIP()) return "sends video over the network (SMPTE 2022/2110), which this program does not set up";
    if (!f.CanDoFrameStore1Display()) return "plays out only from its second frame store, which this program does not use";
    if (f.GetNumCSCs() < 1) return "has no colour converter";
    if (!f.CanDoFrameBufferFormat(NTV2_FBF_ARGB)) return "cannot hold 8-bit RGB pictures";
    return "";
}

static std::string modelOf(CNTV2Card& card)
{
    const NTV2DeviceID id = card.GetDeviceID();
    if (id == DEVICE_ID_IO4KPLUS) return card.GetModelName();   // (its retail name depends on the firmware)
    std::string m = ::NTV2DeviceIDToString(id, true);
    return m.empty() ? card.GetModelName() : m;
}

struct Card { UWord index; std::string key, name, model; };

/** The AJA devices on this computer, with their keys (a second one with the same key gets "x" appended). */
static std::vector<Card> cards()
{
    std::vector<Card> list;
    std::set<std::string> keys;
    for (UWord i = 0; i < 16; i++) {
        CNTV2Card card(i);
        if (!card.IsOpen()) break;
        std::string name = card.GetDisplayName();
        std::string model = modelOf(card);
        if (name.empty()) name = model.empty() ? "AJA card" : model;
        std::string key = keyOf(name);
        while (!keys.insert(key).second) key += "x";
        list.push_back({ i, key, name, model });
    }
    return list;
}

static int list()
{
    auto all = cards();
    if (all.empty()) {
        fprintf(stderr, "no AJA card found (the AJA driver from AJA Desktop Software is not installed, or no card is connected)\n");
        say("[]");
        return 0;
    }
    std::string o = "[";
    bool firstCard = true;
    for (auto& c : all) {
        CNTV2Card card(c.index);
        if (!card.IsOpen()) continue;
        std::string why = unusable(card);
        if (!why.empty()) { fprintf(stderr, "%s %s\n", c.name.c_str(), why.c_str()); continue; }
        Outputs outs = outputsOf(card);
        std::string modes;
        for (const Mode& m : kModes) {
            if (!canPlay(card, outs, m)) continue;
            char fps[32]; snprintf(fps, sizeof fps, "%.2f", (double)m.num / (double)m.den);
            char item[512];
            snprintf(item, sizeof item, "{\"id\":%s,\"name\":%s,\"w\":%d,\"h\":%d,\"fps\":%s,\"interlaced\":%s}",
                quote(m.id).c_str(), quote(m.name).c_str(), m.w, m.h, fps, m.interlaced ? "true" : "false");
            if (!modes.empty()) modes += ",";
            modes += item;
        }
        if (modes.empty()) { fprintf(stderr, "%s has no output for the formats this program offers\n", c.name.c_str()); continue; }
        if (!firstCard) o += ",";
        firstCard = false;
        o += "{\"key\":" + quote(c.key) + ",\"name\":" + quote(c.name) + ",\"model\":" + quote(c.model) + ",\"modes\":[" + modes + "]}";
    }
    o += "]";
    say(o);
    return 0;
}

// ---------------------------------------------------------------------------------------------------- playing out

static std::atomic<bool> gQuit(false);
static std::atomic<bool> gDone(false);

#ifdef _WIN32
static BOOL WINAPI onConsoleEvent(DWORD)
{
    gQuit = true;
    for (int i = 0; i < 80 && !gDone; i++) Sleep(50);   // give the card back before Windows ends the program
    return TRUE;
}
#else
static void onSignal(int) { gQuit = true; }
#endif

/** Returns after the next frame boundary of the output (both fields of an interlaced frame), so that a frame switched to
    before the call is on air and the one before it is free. Copes with a wait that returns at once (an old event). */
static void waitNextFrame(CNTV2Card& card, bool interlaced)
{
    ULWord c0 = 0, c1 = 0;
    const bool counts = card.GetOutputVerticalInterruptCount(c0, kCh);
    for (int i = 0; i < 8; i++) {
        card.WaitForOutputVerticalInterrupt(kCh);
        if (counts) {
            if (!card.GetOutputVerticalInterruptCount(c1, kCh)) return;
            if (c1 == c0) continue;
            c0 = c1;
        }
        if (!interlaced) return;
        NTV2FieldID field = NTV2_FIELD0;
        if (!card.GetOutputFieldID(kCh, field) || field == NTV2_FIELD0) return;
    }
}

/** The pictures read from the input: the reader fills one buffer, the newest complete one waits (a newer one replaces
    it), the player shows another. Never freed: the reader may still be waiting on its input when the program ends. */
struct Pictures {
    std::mutex m;
    std::condition_variable cv;
    unsigned char* slot[3] = { nullptr, nullptr, nullptr };
    int pending = -1, spare = 2;
    bool ended = false;
};

static void readPictures(Pictures* s, size_t bytes)
{
    int r = 0;
    for (;;) {
        if (!readAll(s->slot[r], bytes)) {
            std::lock_guard<std::mutex> lock(s->m);
            s->ended = true;
            s->cv.notify_all();
            return;
        }
        std::lock_guard<std::mutex> lock(s->m);
        const int waiting = s->pending;
        s->pending = r;
        if (waiting >= 0) r = waiting;                // the picture that was still waiting is dropped
        else { r = s->spare; s->spare = -1; }
        s->cv.notify_all();
    }
}

static unsigned char* pageAligned(size_t bytes)
{
    NTV2Buffer* b = new NTV2Buffer();               // (kept for the life of the program)
    if (!b->Allocate(bytes, true)) return nullptr;
    return (unsigned char*)b->GetHostPointer();
}

static int fail(const std::string& why) { say("error " + why); return 1; }

static int out(const std::string& key, const std::string& modeId)
{
    auto all = cards();
    const Card* found = nullptr;
    for (auto& c : all) if (c.key == key) found = &c;
    if (!found) return fail("the card is not there (is it connected, and is the AJA driver installed?)");
    CNTV2Card card(found->index);
    if (!card.IsOpen()) return fail("the card is not there (is it connected, and is the AJA driver installed?)");
    std::string why = unusable(card);
    if (!why.empty()) return fail("the card " + why);
    DeviceCapabilities& f = card.features();
    const Outputs outs = outputsOf(card);
    const Mode* mode = nullptr;
    for (const Mode& m : kModes) if (modeId == m.id && canPlay(card, outs, m)) mode = &m;
    if (!mode) return fail("the card has no mode " + modeId);

    NTV2FormatDescriptor fd(mode->vf, NTV2_FBF_ARGB, NTV2_VANCMODE_OFF);
    if (!fd.IsValid()) return fail("the card has no mode " + modeId);
    const ULWord w = fd.GetRasterWidth(), h = fd.GetRasterHeight(), row = fd.GetBytesPerRow();
    const ULWord frameBytes = fd.GetTotalBytes();
    const size_t inBytes = (size_t)w * h * 4;
    if (w == 0 || h == 0 || row < w * 4 || frameBytes < row * h) return fail("the card has no mode " + modeId);

    // Take the card: it is ours until we give it back (another program that has it keeps it).
    NTV2TaskMode savedTaskMode = NTV2_TASK_MODE_INVALID;
    card.GetTaskMode(savedTaskMode);
    NTV2XptConnections savedRouting;
    card.GetConnections(savedRouting);
    const int32_t pid = (int32_t)AJAProcess::GetPid();
    if (!card.AcquireStreamForApplication(kAppSignature, pid)) {
        ULWord app = 0; int32_t owner = 0;
        card.GetStreamingApplication(app, owner);
        return fail(owner > 0 ? "another program is using the card (process " + std::to_string(owner) + ")" : "another program is using the card");
    }
    bool subscribed = false;
    auto giveBack = [&]() {
        if (subscribed) card.UnsubscribeOutputVerticalEvent(kCh);
        card.ApplySignalRoute(savedRouting, /*replace*/ true);
        if (NTV2_IS_VALID_TASK_MODE(savedTaskMode)) card.SetTaskMode(savedTaskMode);
        card.ReleaseStreamForApplication(kAppSignature, pid);
    };
    auto failBack = [&](const std::string& why) { giveBack(); return fail(why); };
#ifdef _WIN32
    SetConsoleCtrlHandler(onConsoleEvent, TRUE);
#else
    signal(SIGINT, onSignal);
    signal(SIGTERM, onSignal);
    signal(SIGHUP, onSignal);
#endif
    card.SetTaskMode(NTV2_OEM_TASKS);

    // Frame store 1: the format, 8-bit RGB pictures, playing out (as demos/ntv2player SetUpVideo does).
    card.AutoCirculateStop(kCh);                          // (in case another program left it running)
    NTV2ChannelSet enabled;
    card.GetEnabledChannels(enabled);
    card.DisableChannels(enabled);
    card.EnableChannel(kCh);
    card.SetVANCMode(NTV2_VANCMODE_OFF, kCh);
    card.SetVANCShiftMode(kCh, NTV2_VANCDATA_NORMAL);
    if (!card.SetVideoFormat(mode->vf, /*retail*/ false, /*keepVanc*/ false, kCh)) return failBack("the card did not take the mode " + std::string(mode->name));
    if (mode->wire == 2) card.SetTsiFrameEnable(true, kCh);   // (12G frame store with its own TSI muxer, as demos/ntv2player4k)
    if (!card.SetFrameBufferFormat(kCh, NTV2_FBF_ARGB)) return failBack("the card did not take 8-bit RGB pictures");
    card.SetMode(kCh, NTV2_MODE_DISPLAY);
    card.SetRegisterWriteMode(NTV2_REGWRITE_SYNCTOFRAME, kCh);
    subscribed = card.SubscribeOutputVerticalEvent(kCh);
    card.SetReference(NTV2_REFERENCE_FREERUN);
    card.SetColorSpaceMatrixSelect(NTV2_Rec709Matrix, kCh);
    card.SetColorSpaceRGBBlackRange(NTV2_CSC_RGB_RANGE_FULL, kCh);

    // Black in both frames, frame 0 on air.
    unsigned char* black = pageAligned(frameBytes);
    unsigned char* stage = row == w * 4 ? nullptr : pageAligned(frameBytes);
    Pictures* pics = new Pictures();
    for (auto& s : pics->slot) s = pageAligned(inBytes);
    if (!black || (row != w * 4 && !stage) || !pics->slot[0] || !pics->slot[1] || !pics->slot[2]) return failBack("not enough memory for the pictures");
    for (ULWord k = 0; k < frameBytes; k += 4) { black[k] = 0; black[k + 1] = 0; black[k + 2] = 0; if (k + 3 < frameBytes) black[k + 3] = 255; }
    if (stage) memcpy(stage, black, frameBytes);
    for (ULWord frame = 0; frame < 2; frame++)
        if (!card.DMAWriteFrame(frame, (const ULWord*)black, frameBytes, kCh)) return failBack("the card did not take a picture");
    card.SetOutputFrame(kCh, 0);

    // Routing (as demos/ntv2outputtestpattern RouteOutputSignal): frame store 1 (RGB) -> colour converter 1 -> YCbCr
    // to every SDI output that carries the format, transmitting where a connector is bidirectional, and to HDMI.
    card.ClearRouting();
    const bool verify = f.HasCrosspointConnectROM();
    const NTV2OutputXptID cscOut = ::GetCSCOutputXptFromChannel(kCh, /*key*/ false, /*rgb*/ false);
    if (!card.Connect(::GetCSCInputXptFromChannel(kCh), ::GetFrameStoreOutputXptFromChannel(kCh, /*rgb*/ true), verify))
        return failBack("the card's colour converter could not be connected");
    const NTV2Standard standard = ::GetNTV2StandardFromVideoFormat(mode->vf);
    std::string where;
    int outputs = 0;
    for (UWord i : outs.sdi[mode->wire]) {
        const NTV2Channel sdi = NTV2Channel(i);
        card.SetSDITransmitEnable(sdi, true);             // (does nothing on a card without bidirectional SDI)
        card.SetSDIOutputStandard(i, standard);
        card.SetSDIOutLevelAtoLevelBConversion(i, false);
        card.SetSDIOutRGBLevelAConversion(i, false);
        if (card.Connect(::GetSDIOutputInputXpt(sdi), cscOut, verify)) { outputs++; where += " SDI" + std::to_string(i + 1); }
        else fprintf(stderr, "SDI %d could not be connected\n", i + 1);
    }
    if (outs.hdmi > 0) {
        if (card.Connect(::GetOutputDestInputXpt(NTV2_OUTPUTDESTINATION_HDMI1), cscOut, verify)) { outputs++; where += " HDMI"; }
        else fprintf(stderr, "HDMI could not be connected\n");
    }
    if (f.CanDo12GSDI() && !f.CanDo12gRouting()) {        // (as demos/ntv2player4k: no 6G/12G link grouping on SDI 3)
        card.SetSDIOut6GEnable(NTV2_CHANNEL3, false);
        card.SetSDIOut12GEnable(NTV2_CHANNEL3, false);
    }
    if (outputs == 0) return failBack("the card has no output for " + std::string(mode->name));
    waitNextFrame(card, mode->interlaced);
    waitNextFrame(card, mode->interlaced);
    fprintf(stderr, "%s plays %s on%s\n", found->name.c_str(), mode->name, where.c_str());
    say("ready " + std::to_string(w) + " " + std::to_string(h));

    std::thread(readPictures, pics, inBytes).detach();
    ULWord front = 0, back = 1;
    int showing = 1, errors = 0;                          // pics->slot[1] belongs to the player, [0] to the reader, [2] is spare
    for (;;) {
        int next = -1;
        {
            std::unique_lock<std::mutex> lock(pics->m);
            while (pics->pending < 0 && !pics->ended && !gQuit)
                pics->cv.wait_for(lock, std::chrono::milliseconds(200));
            if (pics->ended || gQuit) break;
            next = pics->pending;
            pics->pending = -1;
            pics->spare = showing;
            showing = next;
        }
        const unsigned char* src = pics->slot[showing];
        if (stage) {
            for (ULWord y = 0; y < h; y++) memcpy(stage + (size_t)y * row, src + (size_t)y * w * 4, (size_t)w * 4);
            src = stage;
        }
        if (!card.DMAWriteFrame(back, (const ULWord*)src, stage ? frameBytes : (ULWord)inBytes, kCh)) {
            if (++errors == 25) say("error the card stopped taking pictures");
            continue;
        }
        errors = 0;
        card.SetOutputFrame(kCh, back);
        waitNextFrame(card, mode->interlaced);            // now "back" is on air and "front" is free
        const ULWord t = front; front = back; back = t;
    }

    // Black on the outputs, then the card goes back as it was.
    card.DMAWriteFrame(back, (const ULWord*)black, frameBytes, kCh);
    card.SetOutputFrame(kCh, back);
    waitNextFrame(card, mode->interlaced);
    card.DMAWriteFrame(front, (const ULWord*)black, frameBytes, kCh);
    giveBack();
    gDone = true;
    return 0;
}

int main(int argc, char** argv)
{
    keepStdoutForProtocol();
    if (argc >= 2 && std::string(argv[1]) == "list") return list();
    if (argc >= 4 && std::string(argv[1]) == "out") return out(argv[2], argv[3]);
    fprintf(stderr, "widescreen-aja list | out <card key> <mode id>\n");
    return 2;
}
