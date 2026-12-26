#include "3FP/Audio/MonitorSession.h"
#include "3FP/Audio/MonitorDevicePipeline.h"
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <limits>
#include <thread>
#include <vector>
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr,"line %d: %s\n",__LINE__,#c); return 1; } } while(false)

static_assert(sizeof(FFF3FPMonitorCommand)==40 && sizeof(FFF3FPMonitorSnapshot)==408);
static_assert(sizeof(FFF3FPMonitorBypassState)==32);
static_assert(offsetof(FFF3FPMonitorBypassState,appliedRequest)==16);
static_assert(offsetof(FFF3FPMonitorBypassState,effectiveBypassed)==24);

static int BypassTransparencyAndSettings() {
    MonitorSession m;
    m.Attach(2,48000,3,false,true,123); m.Pause(false);
    FFF3FPMonitorCommand c{sizeof(c),1,m.Generation(),1,1,0,5,1,2,-20};
    CHECK(m.Apply(c));
    float active[]={.25f,-.5f}; m.Prepare(active,1,32,true,1); m.Commit(true);
    CHECK(std::fabs(active[0]+.05f)<1.e-7f && active[1]==0);

    c.action=7; c.value=1; ++c.requestId; CHECK(m.Apply(c));
    FFF3FPMonitorSnapshot s{}; m.Read(s);
    CHECK(s.mode==5 && s.soloMask==1 && s.muteMask==2 && s.dimDb==-20);
    FFF3FPMonitorBypassState b{}; m.ReadBypass(b);
    CHECK(b.size==32 && b.version==1 && b.generation==c.generation && !b.reserved);
    CHECK(b.requestId==2 && b.bypassed && !b.effectiveBypassed && b.appliedRequest==1);

    // DIM has already reached -20 dB. The first bypassed frame must be exact,
    // including signed zero, without waiting for the former gain ramp.
    const std::array<float,8> original{.125f,-.25f,-0.f,.875f,1.f,-1.f,.001f,-.002f};
    auto floats=original; m.Prepare(floats.data(),4,32,true,0); m.Commit(true);
    CHECK(!std::memcmp(floats.data(),original.data(),sizeof(floats)));
    m.ReadBypass(b); CHECK(b.effectiveBypassed && b.appliedRequest==2);

    // Subscribing must only meter the already processed input; it must not
    // round a transparent s32 path through float or undo master attenuation.
    c.action=3; c.value=1; CHECK(m.Apply(c));
    const std::array<std::int32_t,8> original32{123456789,-987654321,
        (std::numeric_limits<std::int32_t>::max)(),(std::numeric_limits<std::int32_t>::min)(),1,-1,19739142,-20894712};
    auto ints=original32; m.Prepare(ints.data(),4,32,false,.25f); m.Commit(true);
    CHECK(!std::memcmp(ints.data(),original32.data(),sizeof(ints)));
    const std::array<std::int16_t,8> original16{32767,-32768,1,-1,12345,-23456,0,0};
    auto shorts=original16; m.Prepare(shorts.data(),4,16,false,1); m.Commit(true);
    CHECK(!std::memcmp(shorts.data(),original16.data(),sizeof(shorts)));
    floats=original; m.Prepare(floats.data(),4,32,true,1); m.Commit(true);
    CHECK(!std::memcmp(floats.data(),original.data(),sizeof(floats)));
    m.Read(s); CHECK(s.sequence==3 && s.peak[0]==1 && s.peak[1]==1);

    // Every channel audition mode stays editable while bypassed. Its preserved
    // configuration is visible in the original snapshot and resumes on exit.
    c.action=1;
    for (std::uint32_t mode=1;mode<=6;++mode) {
        c.mode=mode; ++c.requestId; CHECK(m.Apply(c));
        floats=original; m.Prepare(floats.data(),4,32,true,1); m.Commit(true);
        CHECK(!std::memcmp(floats.data(),original.data(),sizeof(floats)));
        m.Read(s); CHECK(s.mode==mode && s.soloMask==1 && s.muteMask==2 && s.dimDb==-20);
    }
    c.action=7; c.value=0; ++c.requestId; CHECK(m.Apply(c));
    m.ReadBypass(b); CHECK(!b.bypassed && b.effectiveBypassed && b.appliedRequest+1==c.requestId);
    float resumed[]={.25f,-.5f}; m.Prepare(resumed,1,32,true,1); m.Commit(true);
    CHECK(std::fabs(resumed[0]+.0125f)<1.e-7f && resumed[1]==0);
    m.ReadBypass(b); CHECK(!b.bypassed && !b.effectiveBypassed && b.appliedRequest==c.requestId);
    std::puts("PASS bypass transparency, preserved settings and original ABI");
    return 0;
}

static int BypassCutAndLifecycle() {
    MonitorSession m; m.Attach(2,48000,3,false,true,123); m.Pause(false);
    FFF3FPMonitorCommand c{sizeof(c),1,m.Generation(),1,1,0,6,1,2,-20}; CHECK(m.Apply(c));
    c.action=6; c.value=1; ++c.requestId; CHECK(m.Apply(c));
    c.action=7; ++c.requestId; CHECK(m.Apply(c));
    std::int16_t cut[]={32767,-32768}; m.Prepare(cut,1,16,false,1); m.Commit(true);
    CHECK(!cut[0] && !cut[1]);
    FFF3FPMonitorSnapshot s{}; m.Read(s); CHECK(s.cut);
    FFF3FPMonitorBypassState b{}; m.ReadBypass(b); CHECK(b.bypassed && b.effectiveBypassed);
    c.action=5; ++c.requestId; CHECK(m.Apply(c)); m.Read(s); m.ReadBypass(b);
    CHECK(!s.mode && !s.soloMask && !s.muteMask && !s.dimDb && s.cut && b.bypassed);
    float silence[]={.25f,-.5f}; m.Prepare(silence,1,32,true,1); m.Commit(true);
    CHECK(silence[0]==0 && silence[1]==0);
    c.action=6; c.value=0; ++c.requestId; CHECK(m.Apply(c));
    const std::int32_t original[]={123456789,-987654321};
    std::int32_t restored[2]; std::memcpy(restored,original,sizeof(restored));
    m.Prepare(restored,1,32,false,1); m.Commit(true);
    CHECK(!std::memcmp(restored,original,sizeof(restored)));

    // Resetting meters begins a new segment; the old successful output is not
    // a receipt for that segment. The requested bypass itself is retained.
    c.action=2; ++c.requestId; CHECK(m.Apply(c)); m.ReadBypass(b);
    CHECK(b.bypassed && !b.effectiveBypassed && !b.appliedRequest);
    m.Prepare(restored,1,32,false,1); m.Commit(true); m.ReadBypass(b);
    CHECK(b.effectiveBypassed && b.appliedRequest==c.requestId);
    m.Detach(); m.ReadBypass(b);
    CHECK(!b.bypassed && !b.effectiveBypassed && !b.requestId && !b.appliedRequest);
    c.action=7; c.value=1; CHECK(!m.Apply(c));
    m.Attach(2,48000,3,false,true,456); m.ReadBypass(b);
    CHECK(!b.bypassed && !b.effectiveBypassed && !b.requestId && !b.appliedRequest);
    CHECK(!m.Apply(c)); c.generation=b.generation; CHECK(m.Apply(c));
    m.Attach(2,48000,3,true,true,789); c.generation=m.Generation(); CHECK(!m.Apply(c));
    m.ReadBypass(b); CHECK(!b.bypassed && !b.effectiveBypassed);
    std::puts("PASS bypass CUT priority, clear-audition and endpoint lifecycle");
    return 0;
}

static int BypassCancelsTests() {
    MonitorSession m; m.Attach(2,48000,3,false,true,123); m.Pause(false);
    FFF3FPMonitorCommand c{sizeof(c),1,m.Generation(),1,4,1}; CHECK(m.Apply(c));
    float input[]={.125f,-.25f}; m.Prepare(input,1,32,true,1); m.Commit(true);
    CHECK(m.Test(1,1,-60,0,0));
    std::array<float,512> noise{}; m.Prepare(noise.data(),256,32,true,1); m.Commit(true);
    bool heard=false; for (std::size_t i=0;i<noise.size();i+=2) { CHECK(!noise[i+1]); heard|=noise[i]!=0; }
    CHECK(heard);
    c.action=7; ++c.requestId; CHECK(m.Apply(c));
    FFF3FPMonitorSnapshot s{}; m.Read(s);
    CHECK(!s.testAllowed && !s.testing && !m.Test(1,1,-60,0,0));
    m.Prepare(input,1,32,true,1); m.Commit(true);
    CHECK(input[0]==.125f && input[1]==-.25f);
    c.value=0; ++c.requestId; CHECK(m.Apply(c)); m.Read(s);
    CHECK(s.testAllowed && !s.testing);
    m.Prepare(input,1,32,true,1); m.Commit(true);
    CHECK(input[0]==.125f && input[1]==-.25f && m.Test(1,1,-60,0,0));

    // Even toggling on/off before the next audio block permanently revokes
    // the running test; enabling an external graph remains a separate gate.
    c.value=1; ++c.requestId; CHECK(m.Apply(c));
    c.value=0; ++c.requestId; CHECK(m.Apply(c)); m.Read(s);
    CHECK(s.testAllowed && !s.testing);
    m.Prepare(input,1,32,true,1); m.Commit(true);
    CHECK(input[0]==.125f && input[1]==-.25f);
    m.SetProcessingActive(true);
    c.value=1; ++c.requestId; CHECK(m.Apply(c));
    c.value=0; ++c.requestId; CHECK(m.Apply(c)); m.Read(s);
    CHECK(!s.testAllowed && !s.testing && !m.Test(1,1,-60,0,0));
    m.SetProcessingActive(false); m.Read(s); CHECK(s.testAllowed && !s.testing);
    std::puts("PASS bypass test cancellation and independent processing gate");
    return 0;
}

static int BypassSubmissionReceipts() {
    MonitorSession m; m.Attach(2,48000,3,false,true,123); m.Pause(false);
    FFF3FPMonitorCommand c{sizeof(c),1,m.Generation(),1,7,1}; CHECK(m.Apply(c));
    FFF3FPMonitorBypassState b{}; m.ReadBypass(b);
    CHECK(b.bypassed && !b.effectiveBypassed && !b.appliedRequest);
    m.Commit(true); m.ReadBypass(b); CHECK(!b.appliedRequest);
    float input[]={.125f,-.25f};
    m.Prepare(input,1,24,false,1); m.Commit(true); m.ReadBypass(b); CHECK(!b.appliedRequest);
    m.Prepare(input,1,32,true,1); m.Commit(false); m.ReadBypass(b);
    CHECK(b.bypassed && !b.effectiveBypassed && !b.appliedRequest);
    m.Prepare(input,1,32,true,1); m.ReadBypass(b); CHECK(!b.appliedRequest);
    m.Commit(true); m.ReadBypass(b); CHECK(b.effectiveBypassed && b.appliedRequest==1);

    // A command arriving after Prepare cannot change that block's receipt.
    m.Prepare(input,1,32,true,1);
    c.value=0; c.requestId=2; CHECK(m.Apply(c)); m.ReadBypass(b);
    CHECK(!b.bypassed && b.requestId==2 && b.effectiveBypassed && b.appliedRequest==1);
    m.Commit(true); m.ReadBypass(b); CHECK(b.effectiveBypassed && b.appliedRequest==1);
    m.Prepare(input,1,32,true,1); m.Commit(false); m.ReadBypass(b);
    CHECK(b.effectiveBypassed && b.appliedRequest==1);
    m.Prepare(input,1,32,true,1); m.Discontinuity(); m.Commit(true); m.ReadBypass(b);
    CHECK(!b.effectiveBypassed && !b.appliedRequest && b.requestId==2);
    m.Prepare(input,1,32,true,1); m.Commit(true); m.ReadBypass(b);
    CHECK(!b.effectiveBypassed && b.appliedRequest==2);
    c.requestId=3; c.value=2; CHECK(!m.Apply(c));
    c.value=1; CHECK(m.Apply(c)); m.Prepare(input,1,32,true,1); m.Commit(true); m.ReadBypass(b);
    CHECK(b.effectiveBypassed && b.appliedRequest==3);
    m.Discontinuity(); m.ReadBypass(b); CHECK(!b.effectiveBypassed && !b.appliedRequest && b.bypassed);
    m.Prepare(input,1,32,true,1); m.Commit(true); m.ReadBypass(b);
    CHECK(b.effectiveBypassed && b.appliedRequest==3);
    std::puts("PASS bypass queued, failed and stale-segment receipts");
    return 0;
}

static int BypassPacketBoundaryRaces() {
    MonitorSession m; m.Attach(2,48000,3,false,true,123); m.Pause(false);
    CHECK(!m.DesiredBypassed());
    FFF3FPMonitorCommand c{sizeof(c),1,m.Generation(),1,1,0,5,0,0,0};
    CHECK(m.Apply(c));
    float input[]={.125f,-.25f};
    m.Prepare(input,1,32,true,1,false); m.Commit(true);
    CHECK(input[0]==-.25f && input[1]==.125f);
    FFF3FPMonitorBypassState b{}; m.ReadBypass(b);
    CHECK(!b.effectiveBypassed && b.appliedRequest==1);

    // The renderer has already fixed false for its packet when the UI asks for
    // true. Audition must still agree with that packet's DSP/latency boundary.
    c.action=7; c.value=1; c.requestId=2; CHECK(m.Apply(c));
    CHECK(m.DesiredBypassed());
    input[0]=.125f; input[1]=-.25f;
    m.Prepare(input,1,32,true,1,false); m.Commit(true); m.ReadBypass(b);
    CHECK(input[0]==-.25f && input[1]==.125f);
    CHECK(b.bypassed && !b.effectiveBypassed && !b.appliedRequest && b.requestId==2);
    input[0]=.125f; input[1]=-.25f;
    m.Prepare(input,1,32,true,1,true); m.Commit(true); m.ReadBypass(b);
    CHECK(input[0]==.125f && input[1]==-.25f && b.effectiveBypassed && b.appliedRequest==2);

    // The opposite race preserves transparent PCM and does not acknowledge the
    // newer restoration request until a packet actually restores processing.
    c.value=0; c.requestId=3; CHECK(m.Apply(c)); CHECK(!m.DesiredBypassed());
    m.Prepare(input,1,32,true,1,true); m.Commit(false); m.ReadBypass(b);
    CHECK(!b.bypassed && b.effectiveBypassed && b.appliedRequest==2);
    m.Prepare(input,1,32,true,1,true); m.Commit(true); m.ReadBypass(b);
    CHECK(input[0]==.125f && input[1]==-.25f && b.effectiveBypassed && !b.appliedRequest);
    m.Prepare(input,1,32,true,1,false); m.Commit(true); m.ReadBypass(b);
    CHECK(input[0]==-.25f && input[1]==.125f && !b.effectiveBypassed && b.appliedRequest==3);
    std::puts("PASS packet-boundary bypass races and deferred request acknowledgement");
    return 0;
}

static int BypassConcurrentReadback() {
    MonitorSession m; m.Attach(2,48000,3,false,true,123); m.Pause(false);
    std::atomic<bool> done{}, bad{};
    std::atomic<unsigned> reads{};
    std::thread reader([&] {
        do {
            FFF3FPMonitorBypassState b{}; m.ReadBypass(b);
            if (b.bypassed!=(b.requestId&1u) || b.effectiveBypassed!=(b.appliedRequest&1u) || b.reserved) bad=true;
            ++reads;
        } while (!done.load());
    });
    bool accepted=true;
    for (std::uint32_t i=1;i<=4000;++i) {
        // High request bits also verify the packed receipt does not truncate IDs.
        FFF3FPMonitorCommand c{sizeof(c),1,m.Generation(),0x80000000u+i,7,i&1u};
        if (!m.Apply(c)) { accepted=false; break; }
        float input[]={.125f,-.25f}; m.Prepare(input,1,32,true,1);
        if (i%37==0) m.Discontinuity();
        m.Commit(i%11!=0);
    }
    done=true; reader.join(); CHECK(accepted && reads.load()>0 && !bad.load());
    std::puts("PASS bypass coherent concurrent requested/applied readback");
    return 0;
}

static bool IntervalHasNoPeak(const FFF3FPMonitorSnapshot& s) {
    for (float v:s.peak) if (v!=MonitorSession::NoIntervalPeak) return false;
    return true;
}

static bool IntervalSubscribe(MonitorSession& m,bool enabled) {
    FFF3FPMonitorCommand c{sizeof(c),1,m.Generation(),1,3,enabled ? 1u : 0u};
    return m.Apply(c);
}

static void IntervalCommit(MonitorSession& m,float left,float right,bool success=true) {
    float pcm[]={left,right}; m.Prepare(pcm,1,32,true,1); m.Commit(success);
}

static int IntervalReadersAndPause() {
    MonitorSession m; m.Attach(2,48000,3,false,true,123); m.Pause(false);
    CHECK(IntervalSubscribe(m,true));
    std::uint64_t cursorA{},cursorB{}; std::uint32_t segmentA{},segmentB{},flags{};
    FFF3FPMonitorSnapshot a{},b{},legacy{};
    CHECK(m.ReadSince(cursorA,segmentA,a,flags));
    CHECK(flags==(MonitorSession::SinceBaseline|MonitorSession::SinceNoNew));
    CHECK(cursorA && segmentA==m.Segment() && IntervalHasNoPeak(a));
    CHECK(a.size==408 && a.version==1 && a.generation==m.Generation());
    CHECK(a.route==1 && a.channels==2 && a.sampleRate==48000 && a.subscribed);
    CHECK(m.ReadSince(cursorB,segmentB,b,flags) && cursorB==cursorA && segmentB==segmentA);

    IntervalCommit(m,.875f,-.125f);
    IntervalCommit(m,.125f,-.375f);
    m.Read(legacy); CHECK(legacy.sequence==2 && legacy.peak[0]==.125f && legacy.peak[1]==.375f);
    CHECK(m.ReadSince(cursorA,segmentA,a,flags));
    CHECK(!flags && a.peak[0]==.875f && a.peak[1]==.375f && a.sequence==2);
    CHECK(a.rms[0]==.125f && a.rms[1]==.375f && a.hold[0]==.875f && a.hold[1]==.375f);
    const auto consumedA=cursorA;
    CHECK(m.ReadSince(cursorA,segmentA,a,flags));
    CHECK(flags==MonitorSession::SinceNoNew && cursorA==consumedA && IntervalHasNoPeak(a));
    CHECK(a.rms[0]==.125f && a.hold[0]==.875f && a.sequence==2);
    CHECK(m.ReadSince(cursorB,segmentB,b,flags));
    CHECK(!flags && cursorB==cursorA && b.peak[0]==.875f && b.peak[1]==.375f);
    m.Read(legacy); CHECK(legacy.peak[0]==.125f && legacy.hold[0]==.875f && legacy.sequence==2);

    // A late subscriber establishes a fresh baseline at the latest block; it
    // does not replay a transient from before this reader existed.
    std::uint64_t late{}; std::uint32_t lateSegment{};
    CHECK(m.ReadSince(late,lateSegment,b,flags));
    CHECK(flags==MonitorSession::SinceBaseline && b.peak[0]==.125f && b.hold[0]==.875f);
    IntervalCommit(m,.25f,-.0625f);
    CHECK(m.ReadSince(cursorA,segmentA,a,flags) && !flags && a.peak[0]==.25f && a.peak[1]==.0625f);
    CHECK(m.ReadSince(cursorB,segmentB,b,flags) && !flags && b.peak[0]==.25f);

    m.Pause(true); m.Read(legacy);
    CHECK(!legacy.running && legacy.peak[0]==0 && legacy.rms[0]==0 && legacy.hold[0]==.875f);
    CHECK(m.ReadSince(cursorA,segmentA,a,flags));
    CHECK(flags==MonitorSession::SinceNoNew && IntervalHasNoPeak(a) && !a.running);
    CHECK(a.rms[0]==.25f && a.rms[1]==.0625f && a.hold[0]==.875f && a.sequence==3);
    m.Pause(false);
    CHECK(m.ReadSince(cursorA,segmentA,a,flags) && flags==MonitorSession::SinceNoNew && IntervalHasNoPeak(a));
    std::puts("PASS interval independent readers, baseline, latest RMS and paused no-new peak");
    return 0;
}

static int IntervalSubmissionAndSubscription() {
    MonitorSession m; m.Attach(2,48000,3,false,true,123); m.Pause(false);
    std::uint64_t cursor{}; std::uint32_t segment{},flags{}; FFF3FPMonitorSnapshot s{};
    CHECK(m.ReadSince(cursor,segment,s,flags));
    const auto empty=cursor;
    // A successful unmeasured block cannot become a measurement when a UI
    // subscription arrives between Prepare and Commit.
    float pcm[]={.75f,-.5f}; m.Prepare(pcm,1,32,true,1);
    CHECK(IntervalSubscribe(m,true)); m.Commit(true);
    CHECK(m.ReadSince(cursor,segment,s,flags));
    CHECK(cursor==empty && flags==MonitorSession::SinceNoNew && IntervalHasNoPeak(s));
    CHECK(s.rms[0]==0 && s.hold[0]==0);

    IntervalCommit(m,1.f,-1.f,false);
    CHECK(m.ReadSince(cursor,segment,s,flags) && cursor==empty && flags==MonitorSession::SinceNoNew);
    m.Commit(true);
    CHECK(m.ReadSince(cursor,segment,s,flags) && cursor==empty && IntervalHasNoPeak(s));
    m.Prepare(pcm,1,24,false,1); m.Commit(true);
    CHECK(m.ReadSince(cursor,segment,s,flags) && cursor==empty && IntervalHasNoPeak(s));
    m.Prepare(pcm,0,32,true,1); m.Commit(true);
    CHECK(m.ReadSince(cursor,segment,s,flags) && cursor==empty && IntervalHasNoPeak(s));

    // The opposite subscription race retains a block that was actually
    // measured and successfully submitted, even if the legacy meters skip it.
    pcm[0]=.5f; pcm[1]=-.25f; m.Prepare(pcm,1,32,true,1);
    CHECK(IntervalSubscribe(m,false)); m.Commit(true);
    CHECK(m.ReadSince(cursor,segment,s,flags));
    CHECK(!flags && cursor>empty && !s.subscribed && s.peak[0]==.5f && s.peak[1]==.25f);
    CHECK(s.rms[0]==.5f && s.hold[0]==.5f);
    const auto measured=cursor;
    IntervalCommit(m,.875f,-.875f);
    CHECK(m.ReadSince(cursor,segment,s,flags));
    CHECK(cursor==measured && flags==MonitorSession::SinceNoNew && IntervalHasNoPeak(s) && s.rms[0]==.5f);
    CHECK(IntervalSubscribe(m,true));
    IntervalCommit(m,.125f,-.0625f);
    CHECK(m.ReadSince(cursor,segment,s,flags));
    CHECK(!flags && s.peak[0]==.125f && s.hold[0]==.5f && s.rms[0]==.125f);
    std::puts("PASS interval successful measured submissions and subscription packet races");
    return 0;
}

static int IntervalSegmentsAndLifecycle() {
    MonitorSession m; m.Attach(2,48000,3,false,true,123); m.Pause(false);
    CHECK(IntervalSubscribe(m,true));
    std::uint64_t cursor{}; std::uint32_t segment{},flags{}; FFF3FPMonitorSnapshot s{};
    CHECK(m.ReadSince(cursor,segment,s,flags));
    IntervalCommit(m,1.f,-.75f);
    CHECK(m.ReadSince(cursor,segment,s,flags) && !flags && s.clips==1 && s.hold[0]==1.f);
    const auto previous=cursor; const auto previousSegment=segment;
    float pcm[]={.875f,-.5f}; m.Prepare(pcm,1,32,true,1);
    m.Discontinuity(); m.Commit(true);
    CHECK(m.ReadSince(cursor,segment,s,flags));
    CHECK(flags==(MonitorSession::SinceBaseline|MonitorSession::SinceNoNew));
    CHECK(cursor==previous && segment!=previousSegment && IntervalHasNoPeak(s));
    CHECK(!s.sequence && !s.clips && s.rms[0]==0 && s.hold[0]==0);
    IntervalCommit(m,.625f,-.25f);
    CHECK(m.ReadSince(cursor,segment,s,flags) && !flags && s.peak[0]==.625f && s.sequence==1);
    CHECK(s.hold[0]==.625f && !s.clips);

    // An unread segment is skipped on discontinuity; only the newest block in
    // the new segment is a baseline, including after an explicit meter reset.
    const auto resetFrom=segment;
    FFF3FPMonitorCommand reset{sizeof(reset),1,m.Generation(),2,2}; CHECK(m.Apply(reset));
    IntervalCommit(m,.75f,-.5f); IntervalCommit(m,.125f,-.0625f);
    CHECK(m.ReadSince(cursor,segment,s,flags));
    CHECK(flags==MonitorSession::SinceBaseline && segment!=resetFrom);
    CHECK(s.peak[0]==.125f && s.hold[0]==.75f && s.sequence==2 && !s.clips);
    CHECK(m.ReadSince(cursor,segment,s,flags) && flags==MonitorSession::SinceNoNew);

    m.Attach(4,96000,0x33,false,true,456); m.Pause(false);
    CHECK(m.ReadSince(cursor,segment,s,flags));
    CHECK(flags==(MonitorSession::SinceBaseline|MonitorSession::SinceNoNew));
    CHECK(IntervalHasNoPeak(s) && s.channels==4 && s.sampleRate==96000 && s.channelMask==0x33);
    CHECK(!s.sequence && !s.clips && s.hold[0]==0);
    CHECK(IntervalSubscribe(m,true));
    float quad[]={.125f,-.25f,.375f,-.5f}; m.Prepare(quad,1,32,true,1); m.Commit(true);
    CHECK(m.ReadSince(cursor,segment,s,flags) && !flags && s.peak[2]==.375f && s.peak[3]==.5f);
    CHECK(s.rms[3]==.5f && s.peak[4]==0 && s.hold[4]==0);
    m.Detach(); CHECK(m.ReadSince(cursor,segment,s,flags));
    CHECK(flags==(MonitorSession::SinceBaseline|MonitorSession::SinceNoNew));
    CHECK(!s.route && !s.channels && IntervalHasNoPeak(s) && s.hold[3]==0);
    m.Attach(2,48000,3,true,true,789);
    CHECK(m.ReadSince(cursor,segment,s,flags));
    CHECK(flags==(MonitorSession::SinceBaseline|MonitorSession::SinceNoNew) && s.route==2 && IntervalHasNoPeak(s));
    std::puts("PASS interval stale-segment rejection, resets and endpoint/format lifecycle");
    return 0;
}

static int IntervalRingCoverage() {
    // Exactly capacity entries fit: losing the oldest entry at capacity+1
    // reports a gap, and the discarded transient must not reappear as a peak.
    for (std::uint32_t extra=0;extra<=1;++extra) {
        MonitorSession m; m.Attach(2,48000,3,false,true,123); m.Pause(false);
        CHECK(IntervalSubscribe(m,true));
        std::uint64_t cursor{}; std::uint32_t segment{},flags{}; FFF3FPMonitorSnapshot s{};
        CHECK(m.ReadSince(cursor,segment,s,flags));
        const auto total=MonitorSession::PeakHistoryCapacity+extra;
        for (std::uint32_t i=0;i<total;++i) {
            const float v=i==0 ? 1.f : (i==total-2 ? .75f : .125f);
            IntervalCommit(m,v,-v*.5f);
        }
        CHECK(m.ReadSince(cursor,segment,s,flags));
        CHECK(flags==(extra ? MonitorSession::SinceGap : 0u));
        CHECK(s.peak[0]==(extra ? .75f : 1.f) && s.peak[1]==(extra ? .375f : .5f));
        CHECK(s.rms[0]==.125f && s.hold[0]==1.f && s.sequence==total && s.clips==1);
        const auto consumed=cursor;
        CHECK(m.ReadSince(cursor,segment,s,flags));
        CHECK(flags==MonitorSession::SinceNoNew && cursor==consumed && IntervalHasNoPeak(s));
        std::uint64_t late{}; std::uint32_t lateSegment{};
        CHECK(m.ReadSince(late,lateSegment,s,flags));
        CHECK(flags==MonitorSession::SinceBaseline && s.peak[0]==.125f && s.hold[0]==1.f);
        cursor=(std::numeric_limits<std::uint64_t>::max)();
        CHECK(m.ReadSince(cursor,segment,s,flags));
        CHECK(flags==(MonitorSession::SinceBaseline|MonitorSession::SinceGap));
        CHECK(cursor==consumed && s.peak[0]==.125f);
    }
    std::puts("PASS interval ring capacity, overflow suffix and invalid cursor recovery");
    return 0;
}

static int IntervalConcurrentReaders() {
    MonitorSession m; m.Attach(MonitorSession::Max,48000,0xFFFFFF,false,true,123); m.Pause(false);
    CHECK(IntervalSubscribe(m,true));
    std::atomic<bool> start{},done{},bad{};
    std::array<std::atomic<unsigned>,2> reads{},samples{};
    auto reader=[&](std::size_t id) {
        std::uint64_t cursor{}; std::uint32_t segment{};
        while (!start.load()) std::this_thread::yield();
        do {
            const auto oldCursor=cursor; const auto oldSegment=segment;
            FFF3FPMonitorSnapshot s{}; std::uint32_t flags{};
            const bool ok=m.ReadSince(cursor,segment,s,flags);
            ++reads[id];
            if (flags&~7u) bad=true;
            if (!ok) {
                if (cursor!=oldCursor || segment!=oldSegment || flags!=(MonitorSession::SinceGap|MonitorSession::SinceNoNew) ||
                    !IntervalHasNoPeak(s) || s.sequence || s.clips) bad=true;
                for (std::uint32_t ch=0;ch<MonitorSession::Max;++ch) if (s.rms[ch]!=0 || s.hold[ch]!=0) bad=true;
            } else {
                if (!cursor || cursor<oldCursor || !segment) bad=true;
                if ((!oldCursor || segment!=oldSegment) && !(flags&MonitorSession::SinceBaseline)) bad=true;
                const bool noNew=(flags&MonitorSession::SinceNoNew)!=0;
                if (noNew!=IntervalHasNoPeak(s)) bad=true;
                if (s.sequence) {
                    ++samples[id];
                    const float expected=static_cast<float>(s.sequence%257+1)/8192.f;
                    if (s.sequence>797 || s.clips || std::fabs(s.rms[0]-expected)>1.e-6f) bad=true;
                    for (std::uint32_t ch=0;ch<MonitorSession::Max;++ch) {
                        const float scale=static_cast<float>(ch+1);
                        if (std::fabs(s.rms[ch]-expected*scale)>1.e-6f ||
                            std::fabs(s.hold[ch]-s.hold[0]*scale)>1.e-6f || s.hold[ch]<s.rms[ch]) bad=true;
                        if (!noNew && (s.peak[ch]<0 || std::fabs(s.peak[ch]-s.peak[0]*scale)>1.e-6f)) bad=true;
                    }
                } else if (!noNew) bad=true;
            }
            if ((reads[id].load()%17)==0) std::this_thread::yield();
        } while (!done.load());
    };
    std::thread a(reader,0),b(reader,1); start=true;
    std::uint32_t sequence{};
    for (std::uint32_t i=0;i<16000;++i) {
        if (sequence==797) { m.Discontinuity(); sequence=0; }
        ++sequence;
        const float level=static_cast<float>(sequence%257+1)/8192.f;
        std::array<float,MonitorSession::Max> pcm{};
        for (std::uint32_t ch=0;ch<MonitorSession::Max;++ch) pcm[ch]=level*static_cast<float>(ch+1);
        m.Prepare(pcm.data(),1,32,true,1); m.Commit(true);
        if (i%64==0) std::this_thread::yield();
    }
    done=true; a.join(); b.join();
    CHECK(!bad.load() && reads[0].load()>0 && reads[1].load()>0 && samples[0].load()>0 && samples[1].load()>0);
    std::printf("PASS interval coherent 24-channel publication, two readers and segment races (%u/%u reads)\n",
        reads[0].load(),reads[1].load());
    return 0;
}

static int HrtfPreviewReceipts() {
    constexpr unsigned rate=48000;
    MonitorSession m;
    m.Attach(2,rate,3,false,true,11); m.Pause(false);
    const auto gen=m.Generation();
    std::vector<float> source(2*rate,.005f), packet(2*rate,.25f);
    source[1]=-.005f;
    auto start=[&]{ return m.PreviewHrtf(gen,rate,source.data(),rate); };
    FFF3FPMonitorCommand c{sizeof(c),1,gen,1,4,2};
    CHECK(m.Apply(c) && !start());
    m.Prepare(packet.data(),1,32,true,1); m.Commit(true);
    CHECK(!m.Test(1,1,-60,0,0) && !m.PreviewStatus());
    CHECK(!m.PreviewHrtf(gen+1,rate,source.data(),rate));
    CHECK(!m.PreviewHrtf(gen,44100,source.data(),44100));
    CHECK(!m.PreviewHrtf(gen,rate,source.data(),rate+1));
    source[0]=std::numeric_limits<float>::quiet_NaN(); CHECK(!start());
    source[0]=.011f; CHECK(!start()); source[0]=.005f;
    CHECK(start() && m.PreviewStatus()==1 && !start());
    source[0]=0;
    m.Prepare(packet.data(),rate-1,32,true,.5f); m.Commit(true);
    CHECK(packet[0]==.0025f && packet[1]==-.0025f && m.PreviewStatus()==1);
    float tail[]{.5f,.5f,.25f,-.25f};
    m.Prepare(tail,2,32,true,1);
    CHECK(tail[0]==.005f && tail[1]==.005f && tail[2]==.25f && tail[3]==-.25f);
    CHECK(m.PreviewStatus()==1); m.Commit(true); CHECK(m.PreviewStatus()==2);
    CHECK(start()); m.Prepare(packet.data(),rate,32,true,1);
    m.StopTest(); CHECK(!m.PreviewStatus() && start());
    m.Commit(true); CHECK(m.PreviewStatus()==1); // previous packet cannot finish this request
    m.Prepare(packet.data(),rate,32,true,1); m.Commit(false);
    CHECK(!m.PreviewStatus() && !start());
    m.Prepare(tail,1,32,true,1); m.Commit(true);
    CHECK(start()); m.Prepare(tail,1,32,true,0); m.Commit(true);
    CHECK(!m.PreviewStatus() && !start());
    m.Prepare(tail,1,32,true,1); m.Commit(true);
    CHECK(start()); m.Prepare(tail,1,32,true,1,true); m.Commit(true);
    CHECK(!m.PreviewStatus() && !start());
    m.Prepare(tail,1,32,true,1); m.Commit(true);
    CHECK(start()); m.SetProcessingActive(true); CHECK(!m.PreviewStatus() && !start());
    m.SetProcessingActive(false);
    for (unsigned action : {4u,6u,7u,1u}) {
        CHECK(start()); c.action=action; c.value=1; c.muteMask=1;
        CHECK(m.Apply(c) && !m.PreviewStatus() && !start());
        c.value=action==4 ? 2 : 0; c.muteMask=0; CHECK(m.Apply(c));
    }
    CHECK(start()); m.Pause(true); CHECK(!m.PreviewStatus() && !start());
    m.Pause(false); CHECK(!start());
    m.Prepare(tail,1,32,true,1); m.Commit(true);
    CHECK(start()); m.Discontinuity(); CHECK(!m.PreviewStatus() && !start());
    m.Attach(2,rate,3,true,true,12); m.Pause(false); c.action=4; c.generation=m.Generation(); c.value=2;
    CHECK(!m.Apply(c) && !m.PreviewHrtf(c.generation,rate,source.data(),rate));
    m.Attach(6,rate,63,false,true,13); c.generation=m.Generation();
    CHECK(!m.Apply(c) && !m.PreviewHrtf(c.generation,rate,source.data(),rate));
    std::puts("PASS HRTF preview gating, bounded replacement, cancellation and device receipts");
    return 0;
}

static int PendingProcessingInstallKeepsHrtfGateClosed() {
    constexpr unsigned rate=48000;
    MonitorSession m; m.Attach(2,rate,3,false,true,991); m.Pause(false);
    FFF3FPMonitorCommand command{sizeof(command),1,m.Generation(),1,4,2};
    CHECK(m.Apply(command));
    float programme[]={.125f,-.25f};
    m.Prepare(programme,1,32,true,1); m.Commit(true);
    std::vector<float> preview(rate*2u,.001f);
    const auto generation=m.Generation();
    CHECK(m.PreviewHrtf(generation,rate,preview.data(),rate));

    // Model a device packet that sampled inactive before releasing mutex_ for DSP.
    // Worker Install must pre-arm under mutex_ before publishing the new graph.
    const bool stalePacketGate=MonitorDevicePipeline::ShouldGateMonitorAudition(
        false,false,false,0,false);
    CHECK(!stalePacketGate);
    const bool workerPendingGate=MonitorDevicePipeline::ShouldGateMonitorAudition(
        true,false,false,0,false);
    CHECK(workerPendingGate);
    m.SetProcessingActive(workerPendingGate);
    CHECK(!m.PreviewStatus() && !m.PreviewHrtf(generation,rate,preview.data(),rate));
    // Device reacquires mutex_ after DSP. Even if its packet contains no graph,
    // the current pending bit dominates the stale pre-DSP inactive observation.
    const bool packetGate=MonitorDevicePipeline::ShouldGateMonitorAudition(
        true,false,false,0,false);
    CHECK(packetGate);
    m.SetProcessingActive(packetGate);
    CHECK(!m.PreviewHrtf(generation,rate,preview.data(),rate));

    // Once a disabled/removal install has completed, no queued or active graph
    // remains and preview can be submitted again.
    const bool removedGate=MonitorDevicePipeline::ShouldGateMonitorAudition(
        false,false,false,0,false);
    CHECK(!removedGate);
    m.SetProcessingActive(removedGate);
    CHECK(m.PreviewHrtf(generation,rate,preview.data(),rate));
    std::puts("PASS pending monitor-processing install prevents stale packet preview reopening");
    return 0;
}

int main() {
    CHECK(!HrtfPreviewReceipts());
    CHECK(!PendingProcessingInstallKeepsHrtfGateClosed());
    MonitorSession m;
    FFF3FPMonitorSnapshot s{};
    m.Attach(2,48000,3,false,true,123); m.Pause(false); m.Read(s);
    FFF3FPMonitorCommand c{sizeof(c),1,s.generation,1,3,1}; CHECK(m.Apply(c));
    std::int32_t reference[]={123456789,-987654321};
    std::int32_t pcm[2]; std::memcpy(pcm,reference,sizeof(pcm));
    m.Prepare(pcm,1,32,false,1); m.Commit(false); m.Read(s); CHECK(!s.sequence);
    m.Prepare(pcm,1,32,false,1); m.Commit(true); m.Read(s);
    CHECK(!std::memcmp(pcm,reference,sizeof(pcm)) && s.sequence==1 && s.hold[1]>.45f && !s.testAllowed);
    c.action=1; c.mode=4; CHECK(m.Apply(c));
    float lr[]={.5f,-.5f}; m.Prepare(lr,1,32,true,1); m.Commit(true);
    CHECK(lr[0]==.5f && lr[1]==.5f);
    c.mode=0; c.soloMask=2; CHECK(m.Apply(c));
    m.Prepare(lr,1,32,true,1); m.Commit(true); CHECK(!lr[0] && lr[1]==.5f);
    c.soloMask=4; CHECK(!m.Apply(c)); c.soloMask=0;
    c.dimDb=-20; CHECK(m.Apply(c)); m.Prepare(lr,1,32,true,1); m.Commit(true);
    CHECK(std::fabs(lr[1]-.05f)<1.e-6f);
    c.action=4; c.value=3; CHECK(m.Apply(c)); CHECK(!m.Test(1,1,-20,0,0));
    c.value=1; CHECK(m.Apply(c)); CHECK(m.Test(1,1,-6,12,0));
    float noise[2000]{}; m.Prepare(noise,1000,32,true,1); m.Commit(true);
    bool heard=false;
    for(int i=0;i<2000;i+=2){CHECK(noise[i+1]==0 && std::fabs(noise[i])<=.01f);heard|=noise[i]!=0;}
    CHECK(heard); m.Pause(true); m.Read(s); CHECK(!s.testing); m.Pause(false);
    c.action=6; CHECK(m.Apply(c)); c.action=5; CHECK(m.Apply(c));
    short full[]={32767,-32768};m.Prepare(full,1,16,false,1); m.Commit(true);
    CHECK(!full[0] && !full[1]);
    m.Detach(); m.Attach(2,48000,3,true,true,456); CHECK(!m.Apply(c));
    m.Read(s); CHECK(s.route==2 && s.cut && !s.testing);
    c.generation=s.generation; CHECK(!m.Apply(c));
    m.Attach(2,48000,0,false,true,456); m.Pause(false); m.Read(s); CHECK(!s.testAllowed);

    MonitorSession processing;
    processing.Attach(2,48000,3,false,true,789); processing.Pause(false); processing.Read(s);
    FFF3FPMonitorCommand target{sizeof(target),1,s.generation,1,4,1}; CHECK(processing.Apply(target));
    float programme[]={.125f,-.25f};
    processing.Prepare(programme,1,32,true,1); processing.Commit(true); processing.Read(s);
    CHECK(s.testAllowed && !s.testing && processing.Test(1,1,-60,0,0));
    float gatedNoise[512]{}; processing.Prepare(gatedNoise,256,32,true,1); processing.Commit(true);
    heard=false; for (int i=0;i<512;i+=2) { CHECK(gatedNoise[i+1]==0); heard|=gatedNoise[i]!=0; }
    CHECK(heard); processing.Read(s); CHECK(s.testing);
    processing.SetProcessingActive(true); processing.Read(s);
    CHECK(!s.testAllowed && !s.testing && !processing.Test(1,1,-60,0,0));
    processing.Prepare(programme,1,32,true,1); processing.Commit(true); processing.Read(s);
    CHECK(programme[0]==.125f && programme[1]==-.25f && !s.testAllowed && !s.testing);
    processing.SetProcessingActive(false); processing.Read(s);
    CHECK(s.testAllowed && !s.testing);
    processing.Prepare(programme,1,32,true,1); processing.Commit(true);
    CHECK(programme[0]==.125f && programme[1]==-.25f);
    CHECK(processing.Test(1,1,-60,0,0)); processing.Read(s); CHECK(s.testing);
    // A graph enabled and removed before the next block still cancels the test.
    processing.SetProcessingActive(true); processing.SetProcessingActive(false); processing.Read(s);
    CHECK(s.testAllowed && !s.testing);
    processing.Prepare(programme,1,32,true,1); processing.Commit(true);
    CHECK(programme[0]==.125f && programme[1]==-.25f);

    // Endpoint replacement starts with no device graph and requires confirmation.
    processing.SetProcessingActive(true); processing.Attach(2,48000,3,false,true,890);
    processing.Pause(false); processing.Read(s); CHECK(!s.testAllowed && !s.testing);
    target.generation=s.generation; CHECK(processing.Apply(target));
    processing.Prepare(programme,1,32,true,1); processing.Commit(true); processing.Read(s);
    CHECK(s.testAllowed && !s.testing && processing.Test(1,1,-60,0,0));
    processing.SetProcessingActive(true); processing.Detach(); processing.Read(s);
    CHECK(!s.route && !s.testAllowed && !s.testing);
    processing.Attach(2,48000,3,false,true,901); processing.Pause(false); processing.Read(s);
    target.generation=s.generation; CHECK(processing.Apply(target));
    processing.Prepare(programme,1,32,true,1); processing.Commit(true); processing.Read(s);
    CHECK(s.testAllowed && !s.testing && processing.Test(1,1,-60,0,0));
    CHECK(!BypassTransparencyAndSettings());
    CHECK(!BypassCutAndLifecycle());
    CHECK(!BypassCancelsTests());
    CHECK(!BypassSubmissionReceipts());
    CHECK(!BypassPacketBoundaryRaces());
    CHECK(!BypassConcurrentReadback());
    CHECK(!IntervalReadersAndPause());
    CHECK(!IntervalSubmissionAndSubscription());
    CHECK(!IntervalSegmentsAndLifecycle());
    CHECK(!IntervalRingCoverage());
    CHECK(!IntervalConcurrentReaders());
    std::puts("PASS MonitorSessionTests");
}
