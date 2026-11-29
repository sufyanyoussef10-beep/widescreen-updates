// widescreen-decklink: the part of Widescreen for macOS that talks to Blackmagic cards (DeckLink, UltraStudio,
// Intensity). A card is not a display: its pictures go to it through the driver Blackmagic installs with
// "Desktop Video" (/Library/Frameworks/DeckLinkAPI.framework, version 12.0 or newer). The app (electron/lib/cards.js)
// runs this program:
//
//   widescreen-decklink list
//       prints the cards that can play out, as JSON:
//       [{"key","name","model","modes":[{"id","name","w","h","fps","interlaced","bgra"}]}]
//   widescreen-decklink out <card key> <mode id>
//       plays out the pictures it reads on its input, one after another, each W x H x 4 bytes in BGRA order (W and H
//       of the mode). It prints "ready W H bgra|yuv" once the card plays, or "error <why>" and ends.
//       It ends when its input ends.
//
// The interfaces are those of the DeckLink SDK 12.0 (sdk/, Blackmagic Design, Boost Software License 1.0). The key of a
// card is made from its name exactly as the Windows version makes it (DeckLink.cs), so a layout saved on one finds the
// same card on the other.
//
// Built on a Mac when the Mac download is made (.github/workflows/mac.yml):
//   clang++ -std=c++17 -O2 -arch arm64 -arch x86_64 -mmacosx-version-min=11.0 widescreen-decklink.cpp sdk/DeckLinkAPIDispatch.cpp -framework CoreFoundation -o widescreen-decklink
#include "sdk/DeckLinkAPI.h"
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>
#include <unistd.h>

static std::string text(CFStringRef s)
{
    if (!s) return "";
    char buf[1024];
    std::string out = CFStringGetCString(s, buf, sizeof buf, kCFStringEncodingUTF8) ? buf : "";
    CFRelease(s);
    return out;
}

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

static std::string fourcc(uint32_t c)
{
    char s[5] = { (char)((c >> 24) & 255), (char)((c >> 16) & 255), (char)((c >> 8) & 255), (char)(c & 255), 0 };
    for (int i = 0; i < 4; i++) if (s[i] < 32 || s[i] > 126) { char b[12]; snprintf(b, sizeof b, "%08x", c); return b; }
    return s;
}

struct Card { IDeckLink* dl; IDeckLinkOutput* out; std::string key, name, model; };

/** The cards that can play out, with the keys the Windows version gives them. */
static std::vector<Card> cards()
{
    std::vector<Card> list;
    IDeckLinkIterator* it = CreateDeckLinkIteratorInstance();
    if (!it) return list;
    std::set<std::string> keys;
    IDeckLink* dl = nullptr;
    while (it->Next(&dl) == S_OK && dl) {
        CFStringRef n = nullptr, m = nullptr;
        std::string name = dl->GetDisplayName(&n) == S_OK ? text(n) : "";
        std::string model = dl->GetModelName(&m) == S_OK ? text(m) : "";
        if (name.empty()) name = model.empty() ? "Blackmagic card" : model;
        std::string key = keyOf(name);
        while (!keys.insert(key).second) key += "x";          // (two cards with the same name)
        bool plays = true;
        IDeckLinkProfileAttributes* attr = nullptr;
        if (dl->QueryInterface(IID_IDeckLinkProfileAttributes, (void**)&attr) == S_OK && attr) {
            int64_t io = 0;
            if (attr->GetInt(BMDDeckLinkVideoIOSupport, &io) == S_OK && !(io & bmdDeviceSupportsPlayback)) plays = false;
            attr->Release();
        }
        IDeckLinkOutput* out = nullptr;
        if (plays && dl->QueryInterface(IID_IDeckLinkOutput, (void**)&out) == S_OK && out) list.push_back({ dl, out, key, name, model });
        else dl->Release();
        dl = nullptr;
    }
    it->Release();
    return list;
}

static void release(std::vector<Card>& list) { for (auto& c : list) { c.out->Release(); c.dl->Release(); } list.clear(); }

static int list()
{
    IDeckLinkIterator* probe = CreateDeckLinkIteratorInstance();
    if (!probe) { fprintf(stderr, "no Blackmagic driver (Desktop Video 12 or newer) on this Mac\n"); puts("[]"); return 0; }
    probe->Release();
    auto all = cards();
    std::string o = "[";
    bool firstCard = true;
    for (auto& c : all) {
        std::string modes;
        IDeckLinkDisplayModeIterator* mi = nullptr;
        if (c.out->GetDisplayModeIterator(&mi) == S_OK && mi) {
            IDeckLinkDisplayMode* m = nullptr;
            while (mi->Next(&m) == S_OK && m) {
                BMDDisplayMode code = m->GetDisplayMode();
                long w = m->GetWidth(), h = m->GetHeight();
                BMDTimeValue dur = 0; BMDTimeScale scale = 0;
                CFStringRef n = nullptr;
                std::string name = m->GetName(&n) == S_OK ? text(n) : "";
                bool ok = m->GetFrameRate(&dur, &scale) == S_OK && dur > 0 && scale > 0 && w >= 320 && h >= 240;
                bool bgra = false, yuv = false;
                BMDDisplayMode actual;
                if (ok) {
                    c.out->DoesSupportVideoMode(bmdVideoConnectionUnspecified, code, bmdFormat8BitBGRA, bmdNoVideoOutputConversion, bmdSupportedVideoModeDefault, &actual, &bgra);
                    if (!bgra) c.out->DoesSupportVideoMode(bmdVideoConnectionUnspecified, code, bmdFormat8BitYUV, bmdNoVideoOutputConversion, bmdSupportedVideoModeDefault, &actual, &yuv);
                }
                if (ok && (bgra || yuv)) {
                    BMDFieldDominance fd = m->GetFieldDominance();
                    char fps[32]; snprintf(fps, sizeof fps, "%.2f", (double)scale / (double)dur);
                    char item[512];
                    snprintf(item, sizeof item, "{\"id\":%s,\"name\":%s,\"w\":%ld,\"h\":%ld,\"fps\":%s,\"interlaced\":%s,\"bgra\":%s}",
                        quote(fourcc(code)).c_str(), quote(name.empty() ? std::to_string(w) + "x" + std::to_string(h) : name).c_str(), w, h, fps,
                        (fd == bmdLowerFieldFirst || fd == bmdUpperFieldFirst) ? "true" : "false", bgra ? "true" : "false");
                    if (!modes.empty()) modes += ",";
                    modes += item;
                }
                m->Release();
                m = nullptr;
            }
            mi->Release();
        }
        if (modes.empty()) continue;
        if (!firstCard) o += ",";
        firstCard = false;
        o += "{\"key\":" + quote(c.key) + ",\"name\":" + quote(c.name) + ",\"model\":" + quote(c.model) + ",\"modes\":[" + modes + "]}";
    }
    o += "]";
    puts(o.c_str());
    release(all);
    return 0;
}

static unsigned char clampByte(int v) { return (unsigned char)(v < 0 ? 0 : v > 255 ? 255 : v); }

/** BGRA as it comes, or 8-bit YUV 4:2:2 (U Y V Y) with the colours of HD video (BT.709, video levels), as DeckLink.cs does. */
static void convert(const unsigned char* src, unsigned char* dst, long w, long h, long row, bool bgra)
{
    for (long y = 0; y < h; y++) {
        const unsigned char* sp = src + y * w * 4;
        unsigned char* dp = dst + y * row;
        if (bgra) { memcpy(dp, sp, (size_t)w * 4); continue; }
        for (long x = 0; x + 1 < w; x += 2) {
            const unsigned char* a = sp + x * 4; const unsigned char* b = a + 4;
            int r0 = a[2], g0 = a[1], b0 = a[0], r1 = b[2], g1 = b[1], b1 = b[0];
            int y0 = 16 + ((47 * r0 + 157 * g0 + 16 * b0 + 128) >> 8);
            int y1 = 16 + ((47 * r1 + 157 * g1 + 16 * b1 + 128) >> 8);
            int r = r0 + r1, g = g0 + g1, bb = b0 + b1;
            int u = 128 + ((-26 * r - 87 * g + 112 * bb + 256) >> 9);
            int v = 128 + ((112 * r - 102 * g - 10 * bb + 256) >> 9);
            unsigned char* o = dp + x * 2;
            o[0] = clampByte(u); o[1] = clampByte(y0); o[2] = clampByte(v); o[3] = clampByte(y1);
        }
    }
}

static bool readAll(unsigned char* p, size_t n)
{
    while (n > 0) {
        ssize_t r = read(0, p, n);
        if (r <= 0) return false;
        p += r; n -= (size_t)r;
    }
    return true;
}

static int out(const std::string& key, const std::string& modeId)
{
    auto all = cards();
    Card* card = nullptr;
    for (auto& c : all) if (c.key == key) card = &c;
    if (!card) { printf("error the card is not there (is it connected, and is Desktop Video installed?)\n"); fflush(stdout); release(all); return 1; }
    IDeckLinkOutput* output = card->out;
    // the mode
    IDeckLinkDisplayMode* mode = nullptr;
    IDeckLinkDisplayModeIterator* mi = nullptr;
    if (output->GetDisplayModeIterator(&mi) == S_OK && mi) {
        IDeckLinkDisplayMode* m = nullptr;
        while (mi->Next(&m) == S_OK && m) {
            if (!mode && fourcc(m->GetDisplayMode()) == modeId) mode = m; else m->Release();
            m = nullptr;
        }
        mi->Release();
    }
    if (!mode) { printf("error the card has no mode %s\n", modeId.c_str()); fflush(stdout); release(all); return 1; }
    BMDDisplayMode code = mode->GetDisplayMode();
    long w = mode->GetWidth(), h = mode->GetHeight();
    mode->Release();
    BMDDisplayMode actual;
    bool bgra = false;
    output->DoesSupportVideoMode(bmdVideoConnectionUnspecified, code, bmdFormat8BitBGRA, bmdNoVideoOutputConversion, bmdSupportedVideoModeDefault, &actual, &bgra);
    long row = bgra ? w * 4 : w * 2;
    if (output->EnableVideoOutput(code, bmdVideoOutputFlagDefault) != S_OK) { printf("error the card did not take this mode: another program may be using it\n"); fflush(stdout); release(all); return 1; }
    IDeckLinkMutableVideoFrame* frames[2] = { nullptr, nullptr };
    for (int i = 0; i < 2; i++) {
        if (output->CreateVideoFrame((int32_t)w, (int32_t)h, (int32_t)row, bgra ? bmdFormat8BitBGRA : bmdFormat8BitYUV, bmdFrameFlagDefault, &frames[i]) != S_OK || !frames[i]) {
            printf("error no picture memory on the card\n"); fflush(stdout);
            output->DisableVideoOutput(); release(all); return 1;
        }
        void* p = nullptr;
        if (frames[i]->GetBytes(&p) == S_OK && p) {
            unsigned char* d = (unsigned char*)p;
            for (long k = 0; k < row * h; k += 2) { if (bgra) { d[k] = 0; d[k + 1] = (k & 3) == 2 ? 255 : 0; } else { d[k] = 128; d[k + 1] = 16; } }
        }
    }
    output->DisplayVideoFrameSync(frames[0]);
    printf("ready %ld %ld %s\n", w, h, bgra ? "bgra" : "yuv");
    fflush(stdout);
    std::vector<unsigned char> buf((size_t)w * h * 4);
    int which = 1, errors = 0;
    while (readAll(buf.data(), buf.size())) {
        void* p = nullptr;
        IDeckLinkMutableVideoFrame* f = frames[which];
        which ^= 1;
        if (f->GetBytes(&p) != S_OK || !p) continue;
        convert(buf.data(), (unsigned char*)p, w, h, row, bgra);
        if (output->DisplayVideoFrameSync(f) != S_OK) {
            if (++errors == 25) { printf("error the card stopped taking pictures\n"); fflush(stdout); }
        } else errors = 0;
    }
    output->DisableVideoOutput();
    for (auto* f : frames) if (f) f->Release();
    release(all);
    return 0;
}

int main(int argc, char** argv)
{
    if (argc >= 2 && std::string(argv[1]) == "list") return list();
    if (argc >= 4 && std::string(argv[1]) == "out") return out(argv[2], argv[3]);
    fprintf(stderr, "widescreen-decklink list | out <card key> <mode id>\n");
    return 2;
}
