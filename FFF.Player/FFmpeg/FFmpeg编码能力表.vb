''' <summary>
''' 3FP 播放器支持的非 RAW 编码格式与 FFmpeg 解码器候选的单一事实来源。
''' 能力项按编码格式（视频编码 / 音频编码 / 图片编码）划分，而不是按扩展名或封装格式；
''' 每个候选解码器都是同一编码格式的等价实现，检测只判断解码器是否已注册。
''' 图片 RAW（DNG / CR2 / NEF 等）由播放器自带路径处理，不纳入 FFmpeg 能力表、不在详情中显示。
''' </summary>
Friend NotInheritable Class FFmpeg编码能力表
    Friend Const 类别视频 As String = "video"
    Friend Const 类别音频 As String = "audio"
    Friend Const 类别图片 As String = "image"

    ''' <summary>详情窗口内的族系分组，只影响展示，不参与探针协议或能力统计。</summary>
    Friend NotInheritable Class 分组定义
        Friend ReadOnly 键 As String
        Friend ReadOnly 类别 As String
        Friend ReadOnly 标题 As String
        Friend ReadOnly 简称 As String

        Friend Sub New(键 As String, 类别 As String, 标题 As String, 简称 As String)
            Me.键 = 键
            Me.类别 = 类别
            Me.标题 = 标题
            Me.简称 = 简称
        End Sub
    End Class

    Friend Shared ReadOnly 分组主流MPEG As New 分组定义("video.mpeg.main", 类别视频, "主流 MPEG 系（H.264 / HEVC / VVC）", "主流 MPEG")
    Friend Shared ReadOnly 分组AOM As New 分组定义("video.aom", 类别视频, "AOM 系（AV1）", "AOM")
    Friend Shared ReadOnly 分组传统VP As New 分组定义("video.vp", 类别视频, "传统 VP 系（VP6 / VP6F / VP8 / VP9 / Theora）", "传统 VP")
    Friend Shared ReadOnly 分组传统MPEG As New 分组定义("video.mpeg.legacy", 类别视频, "传统 MPEG 系（MPEG-1 / MPEG-2 / MPEG-4 / MS-MPEG4 / H.263 / FLV1）", "传统 MPEG")
    Friend Shared ReadOnly 分组专业编码 As New 分组定义("video.pro", 类别视频, "专业编码（Apple ProRes / APV）", "ProRes / APV")
    Friend Shared ReadOnly 分组MJPEG As New 分组定义("video.mjpeg", 类别视频, "MJPEG（动态 JPEG）", "MJPEG")
    Friend Shared ReadOnly 分组早期专有流媒体 As New 分组定义("video.proprietary", 类别视频, "早期专有流媒体（RealVideo / Windows Media）", "专有流媒体")
    Friend Shared ReadOnly 分组音频 As New 分组定义("audio.all", 类别音频, "音频编码", "音频")
    Friend Shared ReadOnly 分组WebPHEIF As New 分组定义("image.modern", 类别图片, "WebP / HEIC / AVIF 系", "WebP / HEIF")
    Friend Shared ReadOnly 分组JPEG As New 分组定义("image.jpeg", 类别图片, "JPEG 系（JPEG / JPEG-LS / JPEG 2000 / JPEG XL / JPEG XR）", "JPEG")
    Friend Shared ReadOnly 分组PNG As New 分组定义("image.png", 类别图片, "PNG 系（PNG / APNG）", "PNG")
    Friend Shared ReadOnly 分组TIFF位图 As New 分组定义("image.tiff", 类别图片, "TIFF 与常见位图", "TIFF / 位图")
    Friend Shared ReadOnly 分组HDR电影 As New 分组定义("image.hdr", 类别图片, "HDR / 电影图像（OpenEXR / Radiance HDR / DPX）", "HDR / 电影")
    Friend Shared ReadOnly 分组Netpbm As New 分组定义("image.netpbm", 类别图片, "Netpbm 系（PBM / PGM / PPM / PAM）", "Netpbm")
    Friend Shared ReadOnly 分组其他图片 As New 分组定义("image.other", 类别图片, "其他传统图像（GIF / XBM / XPM / XWD / Sun Raster / SGI）", "其他图像")

    Private Shared ReadOnly 分组列表 As IReadOnlyList(Of 分组定义) = New 分组定义() {
        分组主流MPEG, 分组AOM, 分组传统VP, 分组传统MPEG, 分组专业编码, 分组MJPEG,
        分组早期专有流媒体, 分组音频,
        分组WebPHEIF, 分组JPEG, 分组PNG, 分组TIFF位图, 分组HDR电影, 分组Netpbm, 分组其他图片
    }

    Friend Shared ReadOnly Property 全部分组 As IReadOnlyList(Of 分组定义)
        Get
            Return 分组列表
        End Get
    End Property

    Friend NotInheritable Class 定义项
        Friend ReadOnly 键 As String
        Friend ReadOnly 名称 As String
        Friend ReadOnly 类别 As String
        Friend ReadOnly 分组 As 分组定义
        Friend ReadOnly 解码器候选 As String()

        Friend Sub New(键 As String, 名称 As String, 分组 As 分组定义, 解码器 As String)
            Me.键 = 键
            Me.名称 = 名称
            Me.类别 = 分组.类别
            Me.分组 = 分组
            Me.解码器候选 = 解码器.Split("|"c, StringSplitOptions.RemoveEmptyEntries)
        End Sub
    End Class

    Private Shared ReadOnly 定义列表 As IReadOnlyList(Of 定义项) = 创建定义()

    Friend Shared ReadOnly Property 全部 As IReadOnlyList(Of 定义项)
        Get
            Return 定义列表
        End Get
    End Property

    Friend Shared Function 类别标题(类别 As String) As String
        Select Case 类别
            Case 类别视频 : Return "视频"
            Case 类别音频 : Return "音频"
            Case 类别图片 : Return "图片"
            Case Else : Return 类别
        End Select
    End Function

    ''' <summary>供独立探针读取的制表符请求文本：键、类别、显示名称、解码器候选。</summary>
    Friend Shared Function 创建探针请求() As String
        Return String.Join(LF, 定义列表.Select(Function(项) String.Join(ChrW(9), {
            项.键, 项.类别, 项.名称, String.Join("|", 项.解码器候选)})))
    End Function

    Private Const LF As String = vbLf

    Private Shared Function 创建定义() As IReadOnlyList(Of 定义项)
        Dim 列表 As New List(Of 定义项)()
        Dim 添加 As Action(Of String, String, 分组定义, String) =
            Sub(键, 名称, 分组, 解码器)
                列表.Add(New 定义项(键, 名称, 分组, 解码器))
            End Sub

        ' 视频编码（31）
        ' 主流 MPEG 系（H.264 / HEVC / VVC）
        添加("h264", "H.264 / AVC", 分组主流MPEG, "h264")
        添加("hevc", "HEVC / H.265", 分组主流MPEG, "hevc")
        添加("vvc", "VVC / H.266", 分组主流MPEG, "vvc")
        ' AOM 系
        添加("av1", "AV1", 分组AOM, "av1|libdav1d")
        ' 传统 VP 系（VP3 衍生的 Theora 同组）
        添加("vp9", "VP9", 分组传统VP, "vp9")
        添加("vp8", "VP8", 分组传统VP, "vp8")
        添加("vp6", "VP6", 分组传统VP, "vp6")
        添加("vp6f", "VP6F（Flash 透明）", 分组传统VP, "vp6f")
        添加("theora", "Theora", 分组传统VP, "theora")
        ' 传统 MPEG 系（MPEG-1 / MPEG-2 / MPEG-4 / MS-MPEG4；H.263 与 FLV1 按传统 MPEG 归类）
        添加("mpeg1video", "MPEG-1 Video", 分组传统MPEG, "mpeg1video|mpegvideo")
        添加("mpeg2video", "MPEG-2 Video", 分组传统MPEG, "mpeg2video|mpegvideo")
        添加("mpeg4", "MPEG-4 Part 2", 分组传统MPEG, "mpeg4")
        添加("msmpeg4v1", "MS-MPEG4 v1", 分组传统MPEG, "msmpeg4v1|msmpeg4")
        添加("msmpeg4v2", "MS-MPEG4 v2", 分组传统MPEG, "msmpeg4v2|msmpeg4")
        添加("msmpeg4v3", "MS-MPEG4 v3（DivX 3）", 分组传统MPEG, "msmpeg4|msmpeg4v3")
        添加("h263", "H.263", 分组传统MPEG, "h263")
        添加("flv", "FLV1（Sorenson Spark）", 分组传统MPEG, "flv")
        ' 专业编码（Apple ProRes / APV）
        添加("prores", "Apple ProRes", 分组专业编码, "prores")
        添加("apv", "APV（Advanced Professional Video）", 分组专业编码, "apv")
        ' MJPEG 独立成组
        添加("mjpeg", "MJPEG / JPEG", 分组MJPEG, "mjpeg|mjpegb")
        ' 早期专有流媒体（RealVideo / Windows Media）
        添加("rv10", "RealVideo 1.0", 分组早期专有流媒体, "rv10")
        添加("rv20", "RealVideo 2.0", 分组早期专有流媒体, "rv20")
        添加("rv30", "RealVideo 3.0", 分组早期专有流媒体, "rv30")
        添加("rv40", "RealVideo 4.0", 分组早期专有流媒体, "rv40")
        添加("rv60", "RealVideo 6.0", 分组早期专有流媒体, "rv60")
        添加("vc1", "VC-1", 分组早期专有流媒体, "vc1")
        添加("wmv3", "WMV3", 分组早期专有流媒体, "wmv3")
        添加("wmv2", "WMV2", 分组早期专有流媒体, "wmv2")
        添加("wmv1", "WMV1", 分组早期专有流媒体, "wmv1")
        添加("msvideo1", "MS Video 1", 分组早期专有流媒体, "msvideo1")
        添加("indeo3", "Indeo 3", 分组早期专有流媒体, "indeo3")

        ' 音频编码（38）
        添加("mp3", "MP3", 分组音频, "mp3|mp3float")
        添加("flac", "FLAC", 分组音频, "flac")
        添加("alac", "ALAC", 分组音频, "alac")
        添加("aac", "AAC", 分组音频, "aac|aac_fixed")
        添加("opus", "Opus", 分组音频, "opus|libopus")
        添加("vorbis", "Vorbis", 分组音频, "vorbis|libvorbis")
        添加("ac3", "AC-3", 分组音频, "ac3|ac3_fixed")
        添加("eac3", "E-AC-3", 分组音频, "eac3")
        添加("dca", "DTS", 分组音频, "dca")
        添加("ape", "Monkey's Audio（APE）", 分组音频, "ape")
        添加("wavpack", "WavPack", 分组音频, "wavpack")
        添加("tak", "TAK", 分组音频, "tak")
        添加("wmav1", "WMA v1", 分组音频, "wmav1")
        添加("wmav2", "WMA v2", 分组音频, "wmav2")
        添加("wmapro", "WMA Pro", 分组音频, "wmapro")
        添加("wmalossless", "WMA Lossless", 分组音频, "wmalossless")
        添加("amrnb", "AMR-NB", 分组音频, "amrnb|amr_nb|libopencore_amrnb")
        添加("amrwb", "AMR-WB", 分组音频, "amrwb|amr_wb|libopencore_amrwb")
        添加("cook", "RealAudio Cook", 分组音频, "cook")
        添加("sipr", "RealAudio Sipro", 分组音频, "sipr")
        添加("real_144", "RealAudio 1.0（14.4k）", 分组音频, "real_144|ra_144")
        添加("real_288", "RealAudio 2.0（28.8k）", 分组音频, "real_288|ra_288")
        添加("ralf", "RealAudio Lossless", 分组音频, "ralf")
        添加("atrac3", "ATRAC3", 分组音频, "atrac3")
        添加("tta", "TTA / True Audio", 分组音频, "tta")
        添加("mpc7", "Musepack SV7", 分组音频, "mpc7")
        添加("mpc8", "Musepack SV8", 分组音频, "mpc8")
        添加("pcm_u8", "PCM 8-bit unsigned", 分组音频, "pcm_u8")
        添加("pcm_s16le", "PCM 16-bit LE", 分组音频, "pcm_s16le")
        添加("pcm_s24le", "PCM 24-bit LE", 分组音频, "pcm_s24le")
        添加("pcm_s32le", "PCM 32-bit LE", 分组音频, "pcm_s32le")
        添加("pcm_f32le", "PCM 32-bit float LE", 分组音频, "pcm_f32le")
        添加("pcm_s16be", "PCM 16-bit BE", 分组音频, "pcm_s16be")
        添加("pcm_s24be", "PCM 24-bit BE", 分组音频, "pcm_s24be")
        添加("pcm_s32be", "PCM 32-bit BE", 分组音频, "pcm_s32be")
        添加("pcm_f32be", "PCM 32-bit float BE", 分组音频, "pcm_f32be")
        添加("pcm_alaw", "PCM A-law", 分组音频, "pcm_alaw")
        添加("pcm_mulaw", "PCM μ-law", 分组音频, "pcm_mulaw")

        ' 图片编码（31；RAW 由播放器自带路径处理，不列入本表）
        ' WebP / HEIC / AVIF 系
        添加("webp", "WebP", 分组WebPHEIF, "webp")
        添加("webp_anim", "WebP 动画", 分组WebPHEIF, "webp_anim")
        添加("avif", "AVIF（AV1 静帧）", 分组WebPHEIF, "av1|libdav1d")
        添加("heic", "HEIC / HEIF（HEVC 静帧）", 分组WebPHEIF, "hevc")
        添加("heif_vvc", "HEIF（VVC 静帧）", 分组WebPHEIF, "vvc")
        ' JPEG 系
        添加("jpeg", "JPEG", 分组JPEG, "mjpeg|mjpegb")
        添加("jpegls", "JPEG-LS", 分组JPEG, "jpegls")
        添加("jpeg2000", "JPEG 2000", 分组JPEG, "jpeg2000|libopenjpeg")
        添加("jxl", "JPEG XL", 分组JPEG, "libjxl|libjxl_anim|jpegxl")
        添加("jxr", "JPEG XR / HD Photo", 分组JPEG, "libjxr|jpegxr|jxr")
        ' PNG 系
        添加("png", "PNG", 分组PNG, "png")
        添加("apng", "APNG", 分组PNG, "apng")
        ' TIFF 与常见位图
        添加("tiff", "TIFF", 分组TIFF位图, "tiff")
        添加("bmp", "BMP", 分组TIFF位图, "bmp")
        添加("targa", "TGA", 分组TIFF位图, "targa")
        添加("pcx", "PCX", 分组TIFF位图, "pcx")
        添加("qoi", "QOI", 分组TIFF位图, "qoi")
        添加("dds", "DDS", 分组TIFF位图, "dds")
        ' HDR / 电影图像
        添加("exr", "OpenEXR", 分组HDR电影, "exr")
        添加("hdr", "Radiance HDR", 分组HDR电影, "hdr")
        添加("dpx", "DPX", 分组HDR电影, "dpx")
        ' Netpbm 系
        添加("pbm", "PBM", 分组Netpbm, "pbm")
        添加("pgm", "PGM", 分组Netpbm, "pgm")
        添加("ppm", "PPM", 分组Netpbm, "ppm")
        添加("pam", "PAM", 分组Netpbm, "pam")
        ' 其他传统图像
        添加("gif", "GIF", 分组其他图片, "gif")
        添加("xbm", "XBM", 分组其他图片, "xbm")
        添加("xpm", "XPM", 分组其他图片, "xpm")
        添加("xwd", "XWD", 分组其他图片, "xwd")
        添加("sunrast", "Sun Raster", 分组其他图片, "sunrast")
        添加("sgi", "SGI", 分组其他图片, "sgi")

        Return 列表.AsReadOnly()
    End Function
End Class
