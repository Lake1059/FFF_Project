// Standalone media generator/verifier. Uses the same libav testsrc2 and encoder
// options as the Python runners' ffmpeg commands; it is not an ffmpeg shim.
#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
}

namespace {
void Require(bool value, const std::string& message) {
    if (!value) throw std::runtime_error(message);
}
void Check(int result, const char* operation) {
    if (result >= 0) return;
    char error[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(result, error, sizeof(error));
    throw std::runtime_error(std::string(operation) + ": " + error);
}
struct Spec {
    const char* file;
    const char* encoder;
    AVCodecID codec;
    int width, height, fps, frames, gop, bframes;
    const char* format;
    const char* preset;
    const char* params;
    bool interlaced = false;
    bool openGop = false;
    bool pattern = true;
};
const std::vector<Spec> security = {
    {"small.png", "png", AV_CODEC_ID_PNG, 64,64,25,1,0,0,"rgb24",nullptr,nullptr,false,false,false},
    {"small.jpg", "mjpeg", AV_CODEC_ID_MJPEG, 64,64,25,1,0,0,"yuvj444p",nullptr,nullptr,false,false,false},
    {"small.webp", "libwebp", AV_CODEC_ID_WEBP, 64,64,25,1,0,0,"yuv420p",nullptr,nullptr,false,false,false},
    {"small.tiff", "tiff", AV_CODEC_ID_TIFF, 64,64,25,1,0,0,"rgb24",nullptr,nullptr,false,false,false},
    {"small.avif", "libaom-av1", AV_CODEC_ID_AV1, 64,64,25,1,0,0,"yuv420p",nullptr,nullptr,false,false,false},
    {"seek.mp4", "libx264", AV_CODEC_ID_H264,64,64,25,25,25,-1,"yuv420p",nullptr,nullptr}
};
const std::vector<Spec> seekSkip = {
    {"h264.mp4","libx264",AV_CODEC_ID_H264,1920,1080,30,1800,60,2,"yuv420p","ultrafast","scenecut=0"},
    {"interlaced.mp4","libx264",AV_CODEC_ID_H264,1920,1080,30,300,60,2,"yuv420p","ultrafast","tff=1",true},
    {"hevc_open.mp4","libx265",AV_CODEC_ID_HEVC,3840,2160,30,300,60,-1,"yuv420p","ultrafast","open-gop=1:keyint=60:min-keyint=60:scenecut=0",false,true}
};
// All libav owners are released on failures too; incomplete output is retained
// for diagnosis and is never accepted by the verifier.
struct Encoder {
    AVFormatContext* output = nullptr;
    AVCodecContext* codec = nullptr;
    AVFilterGraph* graph = nullptr;
    AVFrame* frame = av_frame_alloc();
    AVPacket* packet = av_packet_alloc();
    ~Encoder() {
        av_packet_free(&packet); av_frame_free(&frame);
        avfilter_graph_free(&graph); avcodec_free_context(&codec);
        if (output) {
            if (output->pb) avio_closep(&output->pb);
            avformat_free_context(output);
        }
    }
};
void Encode(const std::filesystem::path& root, const Spec& s) {
    const auto path = (root / s.file).string();
    Require(!std::filesystem::exists(root / s.file), "refusing to overwrite " + path);
    Encoder e;
    Require(e.frame && e.packet, "allocation failed");
    const auto* encoder = avcodec_find_encoder_by_name(s.encoder);
    Require(encoder, std::string("required encoder is unavailable: ") + s.encoder);
    Check(avformat_alloc_output_context2(&e.output, nullptr, nullptr, path.c_str()), "output context");
    e.codec = avcodec_alloc_context3(encoder);
    Require(e.codec, "codec allocation failed");
    e.codec->width = s.width; e.codec->height = s.height;
    e.codec->pix_fmt = av_get_pix_fmt(s.format);
    e.codec->time_base = AVRational{1,s.fps};
    e.codec->framerate = AVRational{s.fps,1};
    e.codec->sample_aspect_ratio = AVRational{1,1};
    if (s.gop) e.codec->gop_size = s.gop;
    if (s.bframes >= 0) e.codec->max_b_frames = s.bframes;
    if (s.interlaced) {
        e.codec->flags |= AV_CODEC_FLAG_INTERLACED_DCT | AV_CODEC_FLAG_INTERLACED_ME;
        e.codec->field_order = AV_FIELD_TT;
    }
    if (e.output->oformat->flags & AVFMT_GLOBALHEADER) e.codec->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    AVDictionary* options = nullptr;
    if (s.preset) av_dict_set(&options, "preset", s.preset, 0);
    if (s.preset) av_dict_set(&options, "crf", "32", 0);
    if (s.params) av_dict_set(&options, s.codec == AV_CODEC_ID_HEVC ? "x265-params" : "x264-params", s.params, 0);
    const auto opened = avcodec_open2(e.codec, encoder, &options);
    const bool consumed = av_dict_count(options) == 0;
    av_dict_free(&options);
    Check(opened, "encoder open"); Require(consumed, "encoder did not accept all requested options");
    auto* stream = avformat_new_stream(e.output, nullptr);
    Require(stream, "stream allocation failed");
    stream->time_base = e.codec->time_base; stream->avg_frame_rate = e.codec->framerate;
    Check(avcodec_parameters_from_context(stream->codecpar,e.codec), "codec parameters");
    if (!(e.output->oformat->flags & AVFMT_NOFILE)) Check(avio_open(&e.output->pb,path.c_str(),AVIO_FLAG_WRITE),"open output");
    Check(avformat_write_header(e.output,nullptr), "write header");
    e.graph = avfilter_graph_alloc();
    Require(e.graph, "filter allocation failed");
    // avfilter_graph_parse2 links the exact built-in source to a buffersink.
    const auto source = s.pattern ? "testsrc2=size=" : "color=color=black:size=";
    const std::string filter = std::string(source) + std::to_string(s.width) + "x" + std::to_string(s.height) +
        ":rate=" + std::to_string(s.fps) + ",format=pix_fmts=" + s.format;
    AVFilterInOut* inputs = nullptr; AVFilterInOut* outputs = nullptr;
    Check(avfilter_graph_parse2(e.graph,filter.c_str(),&inputs,&outputs),"parse source");
    Require(!inputs && outputs && !outputs->next, "unexpected source filter topology");
    AVFilterContext* sink = nullptr;
    Check(avfilter_graph_create_filter(&sink,avfilter_get_by_name("buffersink"),"sink",nullptr,nullptr,e.graph),"create sink");
    Check(avfilter_link(outputs->filter_ctx,outputs->pad_idx,sink,0),"link sink");
    avfilter_inout_free(&outputs); avfilter_inout_free(&inputs);
    Check(avfilter_graph_config(e.graph,nullptr),"configure filters");
    const auto drain = [&] {
        for (;;) {
            const auto r = avcodec_receive_packet(e.codec,e.packet);
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return;
            Check(r,"receive packet");
            av_packet_rescale_ts(e.packet,e.codec->time_base,stream->time_base);
            e.packet->stream_index = stream->index;
            Check(av_interleaved_write_frame(e.output,e.packet),"write packet");
            av_packet_unref(e.packet);
        }
    };
    for (int i=0;i<s.frames;++i) {
        Check(av_buffersink_get_frame(sink,e.frame),"source frame");
        e.frame->pts = i;
        e.frame->pict_type = AV_PICTURE_TYPE_NONE;
        if (s.interlaced) e.frame->flags |= AV_FRAME_FLAG_INTERLACED | AV_FRAME_FLAG_TOP_FIELD_FIRST;
        Check(avcodec_send_frame(e.codec,e.frame),"encode frame");
        drain(); av_frame_unref(e.frame);
    }
    Check(avcodec_send_frame(e.codec,nullptr),"flush encoder"); drain();
    Check(av_write_trailer(e.output),"write trailer");
    std::printf("GENERATED %s encoder=%s pattern=%s frames=%d\n",s.file,s.encoder,s.pattern?"testsrc2":"black",s.frames);
}
struct Decoder {
    AVFormatContext* input = nullptr;
    AVCodecContext* codec = nullptr;
    AVFrame* frame = av_frame_alloc();
    AVPacket* packet = av_packet_alloc();
    ~Decoder() { av_frame_free(&frame);av_packet_free(&packet);avcodec_free_context(&codec);avformat_close_input(&input); }
};
// MP4 HEVC packets use length-prefixed NAL units. CRA_NUT (21) on later
// keyframes proves this is an open GOP stream, instead of trusting a filename.
bool HasCra(const AVPacket& packet, int lengthBytes) {
    for (int offset=0;offset+lengthBytes+2<=packet.size;) {
        unsigned size=0;
        for (int i=0;i<lengthBytes;++i) size=(size<<8)|packet.data[offset++];
        if (size<2 || size>static_cast<unsigned>(packet.size-offset)) return false;
        if (((packet.data[offset]>>1)&63)==21) return true;
        offset += static_cast<int>(size);
    }
    return false;
}
void Verify(const std::filesystem::path& root, const Spec& s) {
    Decoder d;
    Require(d.frame && d.packet,"decoder allocation failed");
    const auto path=(root/s.file).string();
    Check(avformat_open_input(&d.input,path.c_str(),nullptr,nullptr),"open verification input");
    Check(avformat_find_stream_info(d.input,nullptr),"verification stream info");
    Require(d.input->nb_streams==1,"fixture must contain exactly one video stream: "+path);
    auto* st=d.input->streams[0]; const auto* p=st->codecpar;
    Require(p->codec_id==s.codec && p->width==s.width && p->height==s.height,"fixture codec/size mismatch: "+path);
    const auto* decoder=avcodec_find_decoder(p->codec_id); Require(decoder,"fixture decoder unavailable");
    d.codec=avcodec_alloc_context3(decoder); Require(d.codec,"decoder allocation failed");
    Check(avcodec_parameters_to_context(d.codec,p),"decoder parameters");
    Check(avcodec_open2(d.codec,decoder,nullptr),"open verification decoder");
    int count=0,bframes=0,interlaced=0,keyframes=0,cra=0,lastKey=-1;
    int patternMin=255,patternMax=0;
    // -g alone is a maximum interval. Only recipes that explicitly turn off
    // scenecut promise an exact GOP; security/interlaced keep ffmpeg defaults.
    const bool fixedGop = s.params && std::string(s.params).find("scenecut=0") != std::string::npos;
    const auto receive=[&] {
        for (;;) {
            const auto result=avcodec_receive_frame(d.codec,d.frame);
            if (result==AVERROR(EAGAIN)||result==AVERROR_EOF) return;
            Check(result,"decode fixture");
            Require(d.frame->width==s.width && d.frame->height==s.height,"decoded dimensions changed");
            if (s.pattern) {
                Require(d.frame->data[0] && d.frame->linesize[0] >= d.frame->width,
                    "test pattern has no luma plane");
                for (int y=0;y<d.frame->height;y+=std::max(1,d.frame->height/64)) {
                    const auto* row=d.frame->data[0]+static_cast<std::ptrdiff_t>(y)*d.frame->linesize[0];
                    for (int x=0;x<d.frame->width;x+=std::max(1,d.frame->width/64)) {
                        patternMin=std::min(patternMin,static_cast<int>(row[x]));
                        patternMax=std::max(patternMax,static_cast<int>(row[x]));
                    }
                }
            }
            if (s.frames>1) {
                Require(d.frame->best_effort_timestamp!=AV_NOPTS_VALUE,"fixture has no frame timestamp");
                const auto index=av_rescale_q(d.frame->best_effort_timestamp,st->time_base,AVRational{1,s.fps});
                Require(index==count,"fixture frame timestamps are not contiguous at expected frame rate");
            }
            if (d.frame->flags & AV_FRAME_FLAG_KEY) {
                if (lastKey>=0 && s.gop) {
                    const auto interval=count-lastKey;
                    Require(fixedGop ? interval==s.gop : interval<=s.gop,
                        "fixture GOP interval differs from encoder recipe: previous="+
                        std::to_string(lastKey)+" current="+std::to_string(count));
                }
                lastKey=count; ++keyframes;
            }
            bframes += d.frame->pict_type==AV_PICTURE_TYPE_B;
            interlaced += !!(d.frame->flags&AV_FRAME_FLAG_INTERLACED);
            ++count; av_frame_unref(d.frame);
        }
    };
    int result;
    while ((result=av_read_frame(d.input,d.packet))>=0) {
        if (s.openGop) {
            Require(p->extradata_size>22,"missing HEVC decoder configuration");
            cra += HasCra(*d.packet,(p->extradata[21]&3)+1);
        }
        Check(avcodec_send_packet(d.codec,d.packet),"send fixture packet"); receive(); av_packet_unref(d.packet);
    }
    Require(result==AVERROR_EOF,"fixture read failed before EOF");
    Check(avcodec_send_packet(d.codec,nullptr),"flush fixture decoder");receive();
    Require(count==s.frames,"fixture decoded frame count mismatch: "+path);
    if (fixedGop) Require(keyframes==(s.frames+s.gop-1)/s.gop,"fixture keyframe count mismatch");
    if (s.bframes>0) Require(bframes>0,"fixture must contain B frames");
    if (s.interlaced) Require(interlaced==count,"fixture must contain interlaced frames");
    if (s.openGop) Require(cra>0,"fixture has no HEVC CRA open-GOP access unit");
    if (s.pattern) Require(patternMax-patternMin>=40,"testsrc2 luma pattern is absent or too uniform");
    if (s.frames>1) {
        const auto duration=av_rescale_q(st->duration,st->time_base,AVRational{1,s.fps});
        Require(duration==s.frames,"fixture duration mismatch");
    }
    std::printf("VERIFIED %s codec=%s size=%dx%d frames=%d fps=%d gop=%d keys=%d B=%d interlaced=%d CRA=%d\n",
        s.file,avcodec_get_name(s.codec),s.width,s.height,count,s.fps,s.gop,keyframes,bframes,interlaced,cra);
}
int RunRegression(int argc,char** argv) {
    Require(argc==4||argc==5,"--run-regression <dll> <export> [media-root]");
    const auto module=LoadLibraryA(argv[2]);
    Require(module,"LoadLibrary failed: "+std::to_string(GetLastError()));
    const auto address=GetProcAddress(module,argv[3]);
    Require(address,"regression export missing");
    char loaded[MAX_PATH]{};
    GetModuleFileNameA(module,loaded,MAX_PATH);
    std::printf("REGRESSION_DLL=%s EXPORT=%s\n",loaded,argv[3]);
    std::fflush(stdout);
    if (argc==5) return reinterpret_cast<int(__cdecl*)(const char*)>(address)(argv[4]);
    return reinterpret_cast<int(__cdecl*)()>(address)();
}
}
int main(int argc,char** argv) {
    try {
        if (argc>=2 && std::string(argv[1])=="--run-regression") return RunRegression(argc,argv);
        Require(argc==4,"usage: FixtureGenerator <generate|verify> <security|seek-skip> <output-directory>");
        const auto action=std::string(argv[1]); const auto suite=std::string(argv[2]);
        Require(action=="generate"||action=="verify","unknown action");
        Require(suite=="security"||suite=="seek-skip","unknown fixture suite");
        const std::filesystem::path root=std::filesystem::u8path(argv[3]);
        Require(std::filesystem::is_directory(root),"fixture directory does not exist");
        av_log_set_level(AV_LOG_WARNING);
        const auto& specs=suite=="security"?security:seekSkip;
        if (action=="generate") for (const auto& s:specs) Encode(root,s);
        for (const auto& s:specs) Verify(root,s);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr,"FixtureGenerator FAIL: %s\n",error.what());return 1;
    }
}
