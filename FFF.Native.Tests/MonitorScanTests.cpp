// Standalone test: link the scan/meter sources or FFF.Native.lib; no endpoint.
#define NOMINMAX
#include <windows.h>
#include "3FP/Api/FFF.Player.MonitorScan.h"
#include "IamfScanFixture.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {
using Kind = FFFScanKind;
struct Fixture {
    wchar_t path[MAX_PATH]{};
    ~Fixture() { if (*path) DeleteFileW(path); }
    bool write() {
        wchar_t dir[MAX_PATH]{};
        if (!GetTempPathW(MAX_PATH, dir) || !GetTempFileNameW(dir, L"3fp", 0, path)) return false;
        std::ofstream out(std::filesystem::path(path), std::ios::binary);
        const auto u16 = [&](unsigned x) { out.put(char(x)); out.put(char(x >> 8)); };
        const auto u32 = [&](unsigned x) { u16(x); u16(x >> 16); };
        constexpr unsigned rate = 48000, bytes = 3 * rate * 4;
        out.write("RIFF",4); u32(36 + bytes); out.write("WAVEfmt ",8); u32(16);
        u16(1); u16(2); u32(rate); u32(rate * 4); u16(4); u16(16);
        out.write("data",4); u32(bytes);
        for (unsigned i = 0; i < rate * 3; ++i) {
            // Anti-phase 1 kHz, silence, quiet in-phase, final full scale sample.
            const auto gain = i < rate ? 24000 : (i < 2*rate ? 0 : 2400);
            const int v = i == 3*rate - 1 ? 32767 : int(gain * std::sin(i * 6.283185307179586 / 48));
            u16(v); u16(i < rate ? -v : v);
        }
        out.close(); return out.good();
    }
    bool writeIamf(bool descriptorOnly = false) {
        wchar_t dir[MAX_PATH]{};
        if (!GetTempPathW(MAX_PATH, dir) || !GetTempFileNameW(dir, L"3fp", 0, path)) return false;
        auto bytes = IamfScanFixture::MakeIamfScanFixture();
        // Keep a valid sequence header but cut a required descriptor in half.
        if (descriptorOnly) bytes.resize(64);
        std::ofstream out(std::filesystem::path(path), std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        out.close();
        return out.good();
    }
    struct Segment { unsigned frames; double gain; };
    bool writeSegments(const std::vector<Segment>& segments, bool gaps, unsigned packetFrames) {
        wchar_t dir[MAX_PATH]{};
        if (!GetTempPathW(MAX_PATH, dir) || !GetTempFileNameW(dir, L"3fp", 0, path)) return false;
        std::ofstream out(std::filesystem::path(path), std::ios::binary);
        const auto be32 = [&](unsigned x) {
            for (int shift = 24; shift >= 0; shift -= 8) out.put(char(x >> shift));
        };
        constexpr unsigned rate = 48000;
        // Minimal QuickTime PCM: edit lists insert one-second empty edits between
        // segments. Every media packet has an exact sample duration, so the scan
        // must detect the PTS gaps without a fixture generator or lossy codec.
        unsigned mediaFrames = 0, timelineFrames = 0;
        std::vector<unsigned> sizes;
        for (const auto& segment : segments) {
            mediaFrames += segment.frames;
            timelineFrames += segment.frames;
            for (unsigned pos = 0; pos < segment.frames; pos += packetFrames)
                sizes.push_back(std::min(packetFrames, segment.frames - pos));
        }
        if (gaps) timelineFrames += (unsigned(segments.size()) - 1) * rate;
        const auto box = [&](const char* kind) {
            const auto start = out.tellp(); be32(0); out.write(kind, 4); return start;
        };
        const auto end = [&](std::streampos start) {
            const auto stop = out.tellp(); out.seekp(start); be32(unsigned(stop - start)); out.seekp(stop);
        };
        const auto zeros = [&](unsigned count) { while (count--) out.put(0); };
        const auto matrix = [&] {
            for (const unsigned x : {65536u, 0u, 0u, 0u, 65536u, 0u, 0u, 0u, 0x40000000u}) be32(x);
        };
        const auto ftyp = box("ftyp"); out.write("qt  ", 4); be32(0); out.write("qt  ", 4); end(ftyp);
        const auto mdat = box("mdat");
        const auto dataOffset = unsigned(out.tellp());
        for (const auto& segment : segments) {
            for (unsigned i = 0; i < segment.frames; ++i) {
                const auto value = static_cast<short>(segment.gain * std::sin(i * 6.283185307179586 / 48));
                for (int c = 0; c < 2; ++c) { out.put(char(value)); out.put(char(static_cast<unsigned short>(value) >> 8)); }
            }
        }
        end(mdat);
        const auto moov = box("moov");
        const auto mvhd = box("mvhd"); zeros(12); be32(rate); be32(timelineFrames); be32(65536);
        out.put(1); out.put(0); zeros(10); matrix(); zeros(24); be32(2); end(mvhd);
        const auto trak = box("trak");
        const auto tkhd = box("tkhd"); be32(7); zeros(8); be32(1); be32(0); be32(timelineFrames);
        zeros(12); out.put(1); out.put(0); zeros(2); matrix(); zeros(8); end(tkhd);
        if (gaps) {
            const auto edts = box("edts"), elst = box("elst");
            be32(0); be32(unsigned(segments.size()) * 2 - 1);
            unsigned mediaStart = 0;
            for (unsigned i = 0; i < segments.size(); ++i) {
                if (i) { be32(rate); be32(0xffffffffu); be32(65536); }
                be32(segments[i].frames); be32(mediaStart); be32(65536);
                mediaStart += segments[i].frames;
            }
            end(elst); end(edts);
        }
        const auto mdia = box("mdia");
        const auto mdhd = box("mdhd"); zeros(12); be32(rate); be32(mediaFrames); zeros(4); end(mdhd);
        const auto hdlr = box("hdlr"); zeros(8); out.write("soun", 4); zeros(12); out.put(0); end(hdlr);
        const auto minf = box("minf");
        const auto smhd = box("smhd"); zeros(8); end(smhd);
        const auto dinf = box("dinf"), dref = box("dref"); be32(0); be32(1);
        const auto url = box("url "); be32(1); end(url); end(dref); end(dinf);
        const auto stbl = box("stbl"), stsd = box("stsd"); be32(0); be32(1);
        const auto sowt = box("sowt"); zeros(6); out.put(0); out.put(1); zeros(8);
        out.put(0); out.put(2); out.put(0); out.put(16); zeros(4); be32(rate << 16); end(sowt); end(stsd);
        const auto stts = box("stts"); be32(0); be32(unsigned(sizes.size()));
        for (const auto frames : sizes) { be32(1); be32(frames); } end(stts);
        const auto stsc = box("stsc"); be32(0); be32(1); be32(1); be32(1); be32(1); end(stsc);
        const auto stsz = box("stsz"); be32(0); be32(0); be32(unsigned(sizes.size()));
        for (const auto frames : sizes) be32(frames * 4); end(stsz);
        const auto stco = box("stco"); be32(0); be32(unsigned(sizes.size()));
        unsigned offset = dataOffset;
        for (const auto frames : sizes) { be32(offset); offset += frames * 4; } end(stco);
        end(stbl); end(minf); end(mdia); end(trak); end(moov);
        out.close(); return out.good();
    }
};
struct Capture {
    int tracks = 0, phase = 0, silence = 0, peaks = 0, summaries = 0, gaps = 0, loud = 0,
        references = 0, formats = 0, rate = 0, channels = 0, referenceVersion = 0, gainContract = 0,
        polls = 0, cancelAtPoll = 0, progress = 0;
    bool cancel = false;
    double seconds = 0, maxPeak = -120, samplePeak = -120, integrated = -120, range = 0,
        blocks = 0, a = 0, b = 0, begin = 0, end = 0;
    std::vector<std::uint32_t> presentations;
    std::string layout, timing, error;
    const wchar_t* nestedPath = nullptr;
    FFFResult nested = FFFResult::Success;
    static int __cdecl on(void* context, const FFFScanRecord* rec) {
        auto& self = *static_cast<Capture*>(context);
        switch (rec->kind) {
        case Kind::Poll: return self.cancelAtPoll && ++self.polls >= self.cancelAtPoll;
        case Kind::Track: if (rec->index == 0 && rec->threshold == 2) ++self.tracks; break;
        case Kind::Presentation:
            self.presentations.push_back(static_cast<std::uint32_t>(rec->value));
            break;
        case Kind::Reference:
            ++self.references;
            self.referenceVersion = static_cast<int>(rec->value);
            self.gainContract = static_cast<int>(rec->threshold);
            if (self.nestedPath)
                self.nested = FFF3FP_MonitorScanSources(self.nestedPath, on, context);
            break;
        case Kind::Format:
            ++self.formats;
            self.rate = static_cast<int>(rec->value);
            self.channels = static_cast<int>(rec->threshold);
            self.layout = rec->text;
            break;
        case Kind::Progress: ++self.progress; return self.cancel;
        case Kind::Phase: if (rec->value < -0.99) ++self.phase; break;
        case Kind::Peak: ++self.peaks; break;
        case Kind::Gap: ++self.gaps; break;
        case Kind::Loud: ++self.loud; break;
        case Kind::Silence: ++self.silence; self.a = rec->begin; self.b = rec->end; break;
        case Kind::Summary:
            ++self.summaries;
            if (std::string(rec->text) == "peaks") {
                self.seconds = rec->begin; self.blocks = rec->end;
                self.maxPeak = rec->value; self.samplePeak = rec->threshold;
            } else {
                self.integrated = rec->value; self.range = rec->threshold;
                self.begin = rec->begin; self.end = rec->end; self.timing = rec->text;
            }
            break;
        case Kind::Error:
            self.error = rec->text;
            std::fprintf(stderr, "%s (%d)\n", rec->text, rec->index);
            break;
        default: break;
        }
        return 0;
    }
    FFFResult scan(const wchar_t* file, int index, double from = 0, double to = 0) {
        return FFF3FP_MonitorScan(file, index, from, to, -1, -60, 0.5, -15, on, this);
    }
    FFFResult sources(const wchar_t* file) {
        return FFF3FP_MonitorScanSources(file, on, this);
    }
    FFFResult presentation(const wchar_t* file, std::uint32_t id, double from = 0, double to = 0) {
        return FFF3FP_MonitorScanPresentation(file, id, from, to, -1, -60, 0.5, -15, on, this);
    }
};
}
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "failed line %d: %s\n", __LINE__, #expr); return 1; } } while (false)
int main() {
    Fixture wav;
    CHECK(wav.write());
    Capture probe, aborted, whole, range, invalid;
    CHECK(invalid.scan(L"https://invalid.test/a.wav", -1) == FFFResult::NotSupported);
    CHECK(invalid.scan(wav.path, -1, 1, 1) == FFFResult::InvalidArgument);
    CHECK(invalid.scan(wav.path, 99) == FFFResult::NotSupported);
    CHECK(probe.scan(wav.path, -2) == FFFResult::Success && probe.tracks == 1 && probe.summaries == 0);
    aborted.cancel = true;
    CHECK(aborted.scan(wav.path, 0) == FFFResult::InvalidState && aborted.summaries == 0);
    CHECK(whole.scan(wav.path, -1) == FFFResult::Success && whole.summaries == 2);
    CHECK(whole.phase == 1 && whole.peaks == 1 && whole.silence == 1);
    CHECK(std::abs(whole.a - 1) < 1e-6 && std::abs(whole.b - 2) < 1e-6);
    CHECK(whole.maxPeak > -0.01 && whole.integrated > -10 && std::abs(whole.seconds - 3) < 1e-6);
    CHECK(range.scan(wav.path, 0, 1.123, 1.924) == FFFResult::Success);
    CHECK(std::abs(range.seconds - 0.801) < 1e-6 && range.silence == 1);
    CHECK(range.peaks == 0 && range.phase == 0 && range.maxPeak <= -119 && range.integrated <= -119);

    Fixture shortSegments, tinySegments, partial, complete, contiguous, partitioned;
    CHECK(shortSegments.writeSegments({{14400, 24000}, {14400, 24000}}, true, 4800));
    CHECK(tinySegments.writeSegments(std::vector<Fixture::Segment>(10, {2400, 24000}), true, 2400));
    CHECK(partial.writeSegments({{16800, 24000}, {21600, 24000}}, true, 2400));
    CHECK(complete.writeSegments({{288000, 24000}, {288000, 6000}}, true, 4800));
    CHECK(contiguous.writeSegments({{48000, 24000}}, false, 4800));
    CHECK(partitioned.writeSegments({{48000, 24000}}, false, 137));
    Capture shortScan, tinyScan, partialScan, completeScan, regularScan, splitScan;
    CHECK(shortScan.scan(shortSegments.path, 0) == FFFResult::Success);
    std::printf("300 ms segments: gaps %d, blocks %.0f, I %.3f, loud %d\n",
        shortScan.gaps, shortScan.blocks, shortScan.integrated, shortScan.loud);
    CHECK(shortScan.gaps == 1 && std::abs(shortScan.seconds - 0.6) < 1e-6);
    CHECK(shortScan.blocks == 0 && shortScan.integrated == -120 && shortScan.loud == 0);
    CHECK(tinyScan.scan(tinySegments.path, 0) == FFFResult::Success);
    CHECK(tinyScan.gaps == 9 && std::abs(tinyScan.seconds - 0.5) < 1e-6);
    CHECK(tinyScan.blocks == 0 && tinyScan.integrated == -120 && tinyScan.loud == 0);
    CHECK(partialScan.scan(partial.path, 0) == FFFResult::Success);
    CHECK(partialScan.gaps == 1 && partialScan.blocks == 1);
    CHECK(regularScan.scan(contiguous.path, 0) == FFFResult::Success);
    CHECK(splitScan.scan(partitioned.path, 0) == FFFResult::Success);
    CHECK(regularScan.gaps == 0 && splitScan.gaps == 0 && regularScan.blocks == 7);
    CHECK(splitScan.blocks == regularScan.blocks && splitScan.integrated == regularScan.integrated &&
        splitScan.maxPeak == regularScan.maxPeak && splitScan.samplePeak == regularScan.samplePeak);
    CHECK(completeScan.scan(complete.path, 0) == FFFResult::Success);
    // Equal-duration segments retain 57 windows each. Both levels pass the
    // relative gate; average their linear energies, using the steady tone as
    // a reference for the filter response and allowing for PCM quantization.
    constexpr double ratio = 6000.0 / 24000.0;
    const double expectedIntegrated = regularScan.integrated + 10 * std::log10((1 + ratio * ratio) / 2);
    std::printf("Complete segments: I %.3f (reference %.3f), LRA %.3f, blocks %.0f\n",
        completeScan.integrated, expectedIntegrated, completeScan.range, completeScan.blocks);
    CHECK(completeScan.gaps == 1 && completeScan.blocks == 114 && completeScan.range > 11.9);
    CHECK(std::abs(completeScan.integrated - expectedIntegrated) < 0.01);
    CHECK(completeScan.samplePeak == shortScan.samplePeak && completeScan.maxPeak >= shortScan.maxPeak - 0.01);

    Capture wavSources, invalidPresentation;
    CHECK(wavSources.sources(wav.path) == FFFResult::Success && wavSources.tracks == 1 &&
        wavSources.presentations.empty() && wavSources.summaries == 0);
    CHECK(invalidPresentation.presentation(wav.path, 0) == FFFResult::NotSupported &&
        invalidPresentation.summaries == 0 && !invalidPresentation.error.empty());
    CHECK(invalidPresentation.presentation(wav.path, 0, 1, 1) == FFFResult::InvalidArgument);

    Fixture iamf, brokenIamf;
    CHECK(iamf.writeIamf() && brokenIamf.writeIamf(true));
    Capture iamfSources;
    const auto iamfCapability = iamfSources.sources(iamf.path);
#if FFF_WITH_LIBIAMF
    CHECK(iamfCapability == FFFResult::Success && iamfSources.tracks == 0 &&
        iamfSources.summaries == 0 && iamfSources.presentations.size() == 2);
    CHECK(iamfSources.presentations[0] == IamfScanFixture::Presentation0 &&
        iamfSources.presentations[1] == IamfScanFixture::Presentation1);

    Capture iamf0, iamf1, iamfRange, iamfBeyond, iamfMissing, iamfBroken, iamfCancelled,
        iamfPollCancelled, iamfAfterCancel, iamfLegacy;
    iamf0.nestedPath = wav.path;
    CHECK(iamf0.presentation(iamf.path, IamfScanFixture::Presentation0) == FFFResult::Success);
    CHECK(iamf0.nested == FFFResult::ResourceExhausted);
    CHECK(iamf1.presentation(iamf.path, IamfScanFixture::Presentation1) == FFFResult::Success);
    for (const auto* capture : {&iamf0, &iamf1}) {
        CHECK(capture->summaries == 2 && capture->references == 1 && capture->formats == 1);
        CHECK(capture->presentations.size() == 1 && capture->rate == 48000 && capture->channels == 12);
        CHECK(capture->referenceVersion == 1 && capture->gainContract == 2);
        CHECK(capture->timing == "source-samples" && capture->layout == "7.1.4");
        CHECK(std::abs(capture->begin) < 1e-8 &&
            std::abs(capture->end - IamfScanFixture::DurationSeconds) < 1e-8 &&
            std::abs(capture->seconds - IamfScanFixture::DurationSeconds) < 1e-8);
        CHECK(capture->blocks > 0 && capture->integrated > -70 && capture->gaps == 0);
    }
    CHECK(iamf0.presentations.front() == IamfScanFixture::Presentation0 &&
        iamf1.presentations.front() == IamfScanFixture::Presentation1);
    const auto expectedDifference = IamfScanFixture::PresentationGainDifferenceDb;
    CHECK(std::abs(iamf0.integrated - iamf1.integrated - expectedDifference) < 0.01);
    CHECK(std::abs(iamf0.maxPeak - iamf1.maxPeak - expectedDifference) < 0.01);
    CHECK(std::abs(iamf0.samplePeak - iamf1.samplePeak - expectedDifference) < 0.01);
    std::printf("IAMF presentations: I %.3f / %.3f LUFS, TP %.3f / %.3f dBTP, %.3f s\n",
        iamf0.integrated, iamf1.integrated, iamf0.maxPeak, iamf1.maxPeak, iamf0.seconds);

    CHECK(iamfRange.presentation(iamf.path, 1, 1.123, 3.924) == FFFResult::Success);
    CHECK(std::abs(iamfRange.begin - 1.123) < 1e-8 && std::abs(iamfRange.end - 3.924) < 1e-8 &&
        std::abs(iamfRange.seconds - 2.801) < 1e-8 && iamfRange.summaries == 2);
    CHECK(std::abs(iamfRange.integrated - iamf1.integrated) < 0.05);
    CHECK(iamfBeyond.presentation(iamf.path, 0, 6, 7) == FFFResult::NotSupported &&
        iamfBeyond.summaries == 0 && !iamfBeyond.error.empty());
    CHECK(iamfMissing.presentation(iamf.path, 999) == FFFResult::NotSupported &&
        iamfMissing.summaries == 0 && !iamfMissing.error.empty());
    CHECK(iamfBroken.sources(brokenIamf.path) == FFFResult::NotSupported &&
        iamfBroken.summaries == 0 && !iamfBroken.error.empty());
    CHECK(iamfLegacy.scan(iamf.path, -1) == FFFResult::NotSupported && iamfLegacy.summaries == 0);

    iamfCancelled.cancel = true;
    CHECK(iamfCancelled.presentation(iamf.path, 1) == FFFResult::InvalidState &&
        iamfCancelled.progress > 0 && iamfCancelled.summaries == 0);
    iamfPollCancelled.cancelAtPoll = 1;
    CHECK(iamfPollCancelled.sources(iamf.path) == FFFResult::InvalidState &&
        iamfPollCancelled.summaries == 0);
    CHECK(iamfAfterCancel.sources(iamf.path) == FFFResult::Success &&
        iamfAfterCancel.presentations.size() == 2);
#else
    CHECK(iamfCapability == FFFResult::NotSupported && !iamfSources.error.empty());
    std::printf("SKIP IAMF authored-gain scan: this test build has FFF_WITH_LIBIAMF=0\n");
#endif
    std::printf("MonitorScanTests: passed\n");
    return 0;
}
