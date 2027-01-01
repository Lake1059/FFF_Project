#include "pch.h"
#include "3FP/Audio/MonitorSession.h"
#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <limits>
#include <new>
#include <type_traits>

namespace {
std::int64_t NowMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
template<class T> float Decode(T v) noexcept {
    if constexpr (std::is_same_v<T,float>) return std::isfinite(v) ? v : 0.f;
    else return static_cast<float>(v) / -static_cast<float>((std::numeric_limits<T>::min)());
}
template<class T> T Encode(float v) noexcept {
    if constexpr (std::is_same_v<T,float>) return v;
    else return static_cast<T>(std::clamp(std::round(-static_cast<double>((std::numeric_limits<T>::min)()) * v),
        static_cast<double>((std::numeric_limits<T>::min)()), static_cast<double>((std::numeric_limits<T>::max)())));
}
}
void MonitorSession::ClearLocked() noexcept {
    // Clearing audition restores the full programme without changing bypass
    // or the independent CUT safety control.
    mode_ = solo_ = mute_ = 0; dim_ = 0; StopTest();
}
void MonitorSession::Attach(U channels, U rate, U mask, bool encoded, bool supported, std::uint64_t endpoint) noexcept {
    std::lock_guard lock(control_);
    ++revision_; ++generation_; ClearLocked(); current_ = {}; gain_ = 1;
    processingActive_ = bypass_ = 0;
    target_ = confirmed_ = request_ = applied_ = 0;
    channels_ = channels; rate_ = rate; mask_ = mask; endpoint_ = endpoint;
    route_ = encoded ? 2u : (supported && channels && channels <= Max && rate ? 1u : 3u);
    paused_ = 1; lastBlock_ = 0; Discontinuity(); ++revision_;
}
void MonitorSession::Detach() noexcept {
    std::lock_guard lock(control_); ++revision_; ++generation_; ClearLocked();
    processingActive_ = bypass_ = 0;
    route_ = channels_ = rate_ = confirmed_ = target_ = request_ = applied_ = 0; endpoint_ = 0;
    paused_ = 1; Discontinuity(); ++revision_;
}
void MonitorSession::Pause(bool paused) noexcept {
    paused_ = paused; if (paused) { StopTest(); lastBlock_ = 0; }
}
void MonitorSession::SetProcessingActive(bool active) noexcept {
    processingActive_ = active;
    if (active) StopTest();
}
void MonitorSession::Discontinuity() noexcept {
    ++segment_; StopTest(); lastBlock_ = 0; sequence_ = clips_ = 0;
    for (U i=0; i<Max; ++i) peak_[i] = rms_[i] = hold_[i] = 0.f;
}
bool MonitorSession::Apply(const FFF3FPMonitorCommand& c) noexcept {
    if (c.size < sizeof(c) || c.version != 1 || !c.requestId) return false;
    std::lock_guard lock(control_);
    if (c.generation != generation_) return false;
    if (c.action == 3 && c.value <= 1) { subscribed_ = c.value; return true; }
    if (route_ != 1) return false;
    const U n = channels_;
    if (c.action == 1 && (c.mode > 6 || (c.mode && c.mode != 6 && n != 2) ||
        ((c.soloMask | c.muteMask) >> n) || !std::isfinite(c.dimDb) || c.dimDb > 0 || c.dimDb < -60)) return false;
    if (c.action == 4 && (c.value > 3 || (c.value == 2 && n != 2))) return false;
    if (!c.action || c.action > 7 || c.action == 3 ||
        ((c.action == 6 || c.action == 7) && c.value > 1)) return false;
    ++revision_;
    switch (c.action) {
    case 1: mode_=c.mode; solo_=c.soloMask; mute_=c.muteMask; dim_=c.dimDb;
        if (c.mode || c.soloMask || c.muteMask) preview_=0;
        break;
    case 2: Discontinuity(); break;
    case 4: StopTest(); target_ = c.value == 3 ? 1 : c.value; confirmed_ = c.value == 1; break;
    case 5: ClearLocked(); break;
    case 6: cut_=c.value; if (c.value) StopTest(); break;
    case 7: bypass_=c.value; if (c.value) StopTest(); break;
    }
    request_ = c.requestId; ++revision_; return true;
}
bool MonitorSession::CanTest() const noexcept {
    const auto last = lastBlock_.load();
    return route_ == 1 && confirmed_ && !cut_ && !paused_ && !processingActive_ && !bypass_ && last && NowMs()-last < 250 &&
        mask_ && static_cast<U>(std::popcount(mask_.load())) == channels_;
}
bool MonitorSession::CanPreview() const noexcept {
    const auto last=lastBlock_.load();
    return route_==1 && target_==2 && channels_==2 && (!mask_ || mask_==3) &&
        !mode_ && !solo_ && !mute_ && !cut_ && !paused_ && !processingActive_ && !bypass_ &&
        audible_ && last && NowMs()-last<250;
}
MonitorSession::U MonitorSession::PreviewStatus() const noexcept {
    auto token=preview_.load();
    if ((token&3)==Playing && (!CanPreview() || NowMs()>=previewDeadline_)) {
        if (preview_.compare_exchange_strong(token,0)) return 0;
    }
    return (token&3)==Copying ? 0u : static_cast<U>(token&3);
}
bool MonitorSession::PreviewHrtf(U generation, U rate, const float* stereo, U frames) noexcept {
    std::lock_guard lock(control_);
    if (!stereo || frames!=rate || (rate!=44100 && rate!=48000 && rate!=96000) ||
        generation!=generation_ || rate!=rate_ || !CanPreview() || PreviewStatus()==Playing) return false;
    const auto serial=(++previewSerial_)<<2;
    auto reservation=serial|Copying;
    preview_=reservation;
    if (!previewReading_) {
        std::unique_ptr<float[]> copy(new(std::nothrow) float[2*frames]);
        if (copy) {
            std::copy_n(stereo,2*frames,copy.get());
            if (std::all_of(copy.get(),copy.get()+2*frames,[](float v) {
                return std::isfinite(v) && std::fabs(v)<=.01f;
            }) && CanPreview()) {
                previewPcm_=std::move(copy);
                previewDeadline_=NowMs()+1500;
                return preview_.compare_exchange_strong(reservation,serial|Playing);
            }
        }
    }
    preview_.compare_exchange_strong(reservation,0);
    return false;
}
bool MonitorSession::Test(U speaker, U mode, float levelDb, float trimDb, float delayMs) noexcept {
    std::lock_guard lock(control_);
    if (!CanTest() || !speaker || speaker > 17 || (mode != 1 && mode != 2) ||
        !std::isfinite(levelDb) || !std::isfinite(trimDb) || !std::isfinite(delayMs)) return false;
    // Spatial IDs 1..11 match KS bit positions; top front L starts at bit 12
    // (KS has a top-centre bit before it). Never guess an unknown port.
    const U bit = 1u << (speaker <= 11 ? speaker - 1 : speaker);
    if (!(mask_ & bit)) return false;
    StopTest(); testChannel_ = std::popcount(mask_.load() & (bit-1)); testMode_=mode;
    testGain_ = std::pow(10.f, std::clamp(levelDb + trimDb,-100.f,-40.f)/20.f);
    testDelay_ = static_cast<U>(std::clamp(delayMs,0.f,500.f) * rate_.load() / 1000.f);
    deadline_ = NowMs()+3000;
    if (!CanTest()) { StopTest(); return false; }
    return true;
}
void MonitorSession::Read(FFF3FPMonitorSnapshot& s) const noexcept {
    std::lock_guard lock(control_);
    s={}; s.size=sizeof(s); s.version=1; s.generation=generation_; s.requestId=request_;
    s.route=route_; s.channels=channels_; s.sampleRate=rate_; s.channelMask=mask_; s.target=target_;
    s.mode=mode_; s.soloMask=solo_; s.muteMask=mute_; s.dimDb=dim_; s.cut=cut_;
    s.testAllowed=CanTest(); s.testing=s.testAllowed && deadline_ > NowMs();
    s.running=route_ == 1 && !paused_ && lastBlock_ && NowMs()-lastBlock_ < 250;
    s.subscribed=subscribed_; s.sequence=sequence_; s.appliedRequest=applied_; s.clips=clips_;
    s.endpointKeyLo=static_cast<U>(endpoint_); s.endpointKeyHi=static_cast<U>(endpoint_>>32);
    for (U i=0;i<Max;++i) {
        if (s.running) { s.peak[i]=peak_[i]; s.rms[i]=rms_[i]; }
        s.hold[i]=hold_[i];
    }
}
bool MonitorSession::LoadPeakCommit(std::uint64_t serial, PeakReading& out) const noexcept {
    if (serial < 2) return false;
    const auto& slot=peakHistory_[serial % PeakHistoryCapacity];
    if (slot.stamp.load()!=serial) return false;
    out.first=slot.first.load(); out.segment=slot.segment.load();
    out.sequence=slot.sequence.load(); out.meters.clips=slot.clips.load();
    for (U i=0;i<Max;++i) {
        out.meters.peak[i]=slot.peak[i].load(); out.meters.rms[i]=slot.rms[i].load();
        out.hold[i]=slot.hold[i].load();
    }
    return slot.stamp.load()==serial;
}
void MonitorSession::PublishPeakCommit() noexcept {
    if (!blockMeasured_ || segment_.load()!=blockSegment_) return;
    if (producerPeakSegment_!=blockSegment_) {
        producerPeakSegment_=blockSegment_; producerPeakFirst_=producerPeakSerial_+1;
        producerPeakHold_.fill(0.f);
    }
    const auto serial=++producerPeakSerial_;
    auto& slot=peakHistory_[serial % PeakHistoryCapacity];
    // Sequentially consistent atomic payloads and both stamp checks prevent a
    // reader from accepting any part of a replacement as the preceding entry.
    slot.stamp=0;
    slot.first=producerPeakFirst_; slot.segment=blockSegment_;
    slot.sequence=sequence_.load(); slot.clips=clips_.load();
    for (U i=0;i<Max;++i) {
        producerPeakHold_[i]=std::max(producerPeakHold_[i],block_.peak[i]);
        slot.peak[i]=block_.peak[i]; slot.rms[i]=block_.rms[i]; slot.hold[i]=producerPeakHold_[i];
    }
    slot.stamp=serial;
    publishedPeak_=serial;
}
bool MonitorSession::ReadSince(std::uint64_t& cursor, U& readerSegment,
    FFF3FPMonitorSnapshot& out, U& flags) const noexcept {
    static constexpr U Attempts=4;
    for (U attempt=0;attempt<Attempts;++attempt) {
        const U segment=segment_.load();
        Read(out);
        // Read's control metadata must belong to the same segment as the ring.
        if (segment!=segment_.load()) continue;
        std::fill_n(out.peak,Max,NoIntervalPeak);
        std::fill_n(out.rms,Max,0.f); std::fill_n(out.hold,Max,0.f);
        out.sequence=out.clips=0;
        const auto end=publishedPeak_.load();
        const bool baseline=!cursor || readerSegment!=segment || cursor>end;
        U result=baseline ? SinceBaseline : 0;
        if (cursor>end) result|=SinceGap;
        PeakReading latest{};
        if (end>1 && !LoadPeakCommit(end,latest)) continue;
        if (end==1 || latest.segment!=segment) {
            // No successful measured block exists in this segment yet. Keeping
            // the global high-water mark also skips late old-segment commits.
            result|=SinceNoNew;
        } else {
            if (!latest.first || latest.first>end) continue;
            for (U i=0;i<Max;++i) { out.rms[i]=latest.meters.rms[i]; out.hold[i]=latest.hold[i]; }
            out.sequence=latest.sequence; out.clips=latest.meters.clips;
            if (!baseline && cursor==end) result|=SinceNoNew;
            else {
                for (U i=0;i<Max;++i) out.peak[i]=latest.meters.peak[i];
                if (!baseline) {
                    // Skip previous-segment entries without calling that a
                    // gap. Only loss of this segment's unread entries is loss.
                    const auto retained=end>=PeakHistoryCapacity ? end-PeakHistoryCapacity+1 : 2;
                    auto first=std::max(cursor+1,latest.first);
                    if (first<retained) { first=retained; result|=SinceGap; }
                    // Walk backwards so an overwrite leaves a verified,
                    // contiguous retained suffix, never a detached prefix.
                    for (auto serial=end-1;serial>=first;--serial) {
                        PeakReading entry{};
                        if (!LoadPeakCommit(serial,entry) || entry.segment!=segment || entry.first!=latest.first) {
                            result|=SinceGap; break;
                        }
                        for (U i=0;i<Max;++i) out.peak[i]=std::max(out.peak[i],entry.meters.peak[i]);
                    }
                }
            }
        }
        if (segment!=segment_.load()) continue;
        cursor=end; readerSegment=segment; flags=result;
        return true;
    }
    // A writer or a segment transition won every bounded attempt. Report an
    // unmeasured interval without consuming either of this reader's tokens.
    std::fill_n(out.peak,Max,NoIntervalPeak);
    std::fill_n(out.rms,Max,0.f); std::fill_n(out.hold,Max,0.f);
    out.sequence=out.clips=0; flags=SinceGap|SinceNoNew;
    return false;
}
void MonitorSession::ReadBypass(FFF3FPMonitorBypassState& s) const noexcept {
    std::lock_guard lock(control_);
    s={}; s.size=sizeof(s); s.version=1; s.generation=generation_;
    s.requestId=request_; s.bypassed=bypass_;
    // This API reader can retry a publication; the device never waits for it.
    U revision, appliedSegment;
    std::uint64_t receipt;
    for (;;) {
        revision=bypassAppliedRevision_.load();
        if (revision&1) continue;
        appliedSegment=bypassAppliedSegment_.load(); receipt=bypassApplied_.load();
        if (revision==bypassAppliedRevision_.load()) break;
    }
    const U segment=segment_;
    if (appliedSegment==segment && segment==segment_) {
        s.appliedRequest=static_cast<U>(receipt);
        s.effectiveBypassed=static_cast<U>(receipt>>32);
    }
}
void MonitorSession::Prepare(void* pcm, U frames, U bits, bool floating, float volume) noexcept {
    PrepareBlock(pcm,frames,bits,floating,volume,false,false);
}
void MonitorSession::Prepare(void* pcm, U frames, U bits, bool floating, float volume, bool packetBypassed) noexcept {
    PrepareBlock(pcm,frames,bits,floating,volume,true,packetBypassed);
}
void MonitorSession::PrepareBlock(void* pcm, U frames, U bits, bool floating, float volume,
    bool packetScoped, bool packetBypassed) noexcept {
    pending_=false; blockMeasured_=false;
    if (!pcm || !frames || route_ != 1) return;
    blockSegment_=segment_;
    const U rev=revision_;
    if (!(rev&1)) {
        const Settings candidate{mode_,solo_,mute_,request_,bypass_,dim_};
        if (rev==revision_) current_=candidate;
    }
    blockBypassed_=packetScoped ? static_cast<U>(packetBypassed) : current_.bypassed;
    // A UI command may race the renderer's earlier packet-boundary sample.
    // Report that actual packet's bypass, without acknowledging the mismatched
    // newer request. Keep the preserved audition settings for its next packet.
    blockRequest_=blockBypassed_==current_.bypassed ? current_.request : 0;
    if (floating && bits==32) Process(static_cast<float*>(pcm),frames,volume);
    else if (!floating && bits==16) Process(static_cast<std::int16_t*>(pcm),frames,volume);
    else if (!floating && bits==32) Process(static_cast<std::int32_t*>(pcm),frames,volume);
    else { preview_=0; return; }
    pending_=true;
}
template<class T> void MonitorSession::Process(T* pcm, U frames, float volume) noexcept {
    const U n=channels_, rate=rate_;
    const bool cut=cut_!=0, measure=subscribed_!=0, bypassed=blockBypassed_!=0;
    blockMeasured_=measure;
    const auto until=deadline_.load();
    const bool testing=!bypassed && until>NowMs() && CanTest();
    if (until && !testing) { auto old=until; deadline_.compare_exchange_strong(old,0); }
    if (lastTest_ != until) { elapsed_=0; lastTest_=until; pink_[0]=pink_[1]=pink_[2]=0; }
    const U port=testChannel_, delay=testDelay_, color=testMode_;
    const float testVolume=testGain_.load()*std::clamp(volume,0.f,1.f);
    const float target=cut ? 0.f : (bypassed || current_.dimDb == 0 ? 1.f : std::pow(10.f,current_.dimDb/20.f));
    // Bypass is transparent from its first sample, including after DIM/CUT.
    // Device processing and master gain are outside this audition stage.
    if (bypassed) gain_=target;
    const U ramp=std::min(frames,std::max(1u,rate/200));
    const float step=(target-gain_)/ramp;
    const bool audition=!bypassed && (current_.mode || current_.solo || current_.mute);
    blockAudible_=std::isfinite(volume) && volume>0 && !bypassed;
    auto token=preview_.load();
    if ((token&3)==Playing) {
        if (!blockAudible_ || audition || testing || cut || !CanPreview() || NowMs()>=previewDeadline_) {
            preview_.compare_exchange_strong(token,0);
            token=0;
        } else {
            // Pin before validating the serial. A writer that missed this pin
            // has already invalidated the serial, so we never touch its copy.
            previewReading_=1;
            if (token!=preview_.load()) { previewReading_=0; token=0; }
        }
    } else token=0;
    if (token!=blockPreview_) previewOffset_=0;
    blockPreview_=token;
    const U previewFrames=token ? std::min(frames,rate-previewOffset_) : 0;
    const bool change=testing || audition || target!=1 || gain_!=1;
    block_={};
    if (!change && !measure && !token) return;
    const U mask=mask_;
    const U lfe=(mask&8) ? static_cast<U>(std::popcount(mask & 7u)) : Max;
    for (U f=0; f<frames; ++f,pcm+=n) {
        if (f<ramp) gain_=cut || f+1==ramp ? target : gain_+step;
        float v[Max];
        for (U i=0;i<n;++i) v[i]=Decode(pcm[i]);
        if (f<previewFrames) {
            const auto* lr=previewPcm_.get()+2*(previewOffset_+f);
            const float level=std::min(volume,1.f);
            v[0]=lr[0]*level; v[1]=lr[1]*level;
        } else if (testing) {
            std::fill_n(v,n,0.f);
            if (elapsed_>=delay && port<n && elapsed_<rate*3u) {
                random_ = random_*1664525u+1013904223u;
                const float white=static_cast<float>(random_>>8)/8388608.f-1.f;
                float noise=white;
                if (color==2) {
                    pink_[0]=.99765f*pink_[0]+white*.099046f;
                    pink_[1]=.963f*pink_[1]+white*.2965164f;
                    pink_[2]=.57f*pink_[2]+white*1.0526913f;
                    noise=std::clamp((pink_[0]+pink_[1]+pink_[2]+white*.1848f)*.2f,-1.f,1.f);
                }
                const auto envelope=std::min({1.f,(elapsed_-delay)*100.f/rate,(rate*3u-elapsed_)*100.f/rate});
                v[port]=noise*testVolume*envelope;
            }
            ++elapsed_;
        } else if (audition) {
            switch(current_.mode) {
            case 1: v[1]=v[0]; break;
            case 2: v[0]=v[1]; break;
            case 3: v[0]=v[1]=(v[0]+v[1])*.5f; break;
            case 4: v[0]=v[1]=(v[0]-v[1])*.5f; break;
            case 5: std::swap(v[0],v[1]); break;
            case 6: {
                float sum=0; for(U i=0;i<n;++i) if (i!=lfe) sum+=v[i];
                const auto count=n-(lfe<n ? 1u : 0u);
                for(U i=0;i<n;++i) v[i]=i==lfe || !count ? 0.f : sum/count;
                break;
            }}
            for (U i=0;i<n;++i) if ((current_.mute & (1u<<i)) ||
                (current_.solo && !(current_.solo & (1u<<i)))) v[i]=0;
        }
        for (U i=0;i<n;++i) {
            if (change || f<previewFrames) pcm[i]=Encode<T>(v[i]*gain_);
            if (!measure) continue;
            const float value=std::fabs(Decode(pcm[i]));
            block_.peak[i]=std::max(block_.peak[i],value); block_.rms[i]+=value*value;
            if (value>=1.f) ++block_.clips;
        }
    }
    if (token) { previewOffset_+=previewFrames; previewReading_=0; }
    if (measure) for (U i=0;i<n;++i) block_.rms[i]=std::sqrt(block_.rms[i]/frames);
}
void MonitorSession::Commit(bool success) noexcept {
    if (!pending_) return;
    pending_=false;
    if (!success || segment_!=blockSegment_) { audible_=0; StopTest(); return; }
    audible_=blockAudible_;
    if (blockPreview_ && previewOffset_==rate_) {
        auto expected=blockPreview_;
        preview_.compare_exchange_strong(expected,blockPreview_+Submitted-Playing);
    }
    lastBlock_=NowMs(); applied_=blockRequest_;
    ++bypassAppliedRevision_;
    bypassApplied_=(static_cast<std::uint64_t>(blockBypassed_)<<32) | blockRequest_;
    bypassAppliedSegment_=blockSegment_;
    ++bypassAppliedRevision_;
    if (!subscribed_) { PublishPeakCommit(); return; }
    const U n=channels_;
    for (U i=0;i<n;++i) {
        peak_[i]=block_.peak[i]; rms_[i]=block_.rms[i];
        hold_[i]=std::max(hold_[i].load(),block_.peak[i]);
    }
    clips_+=block_.clips; ++sequence_;
    PublishPeakCommit();
}
