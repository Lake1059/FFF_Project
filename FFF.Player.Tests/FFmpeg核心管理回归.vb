Imports System.IO
Imports System.Linq
Imports System.Windows.Forms
Imports FFF.Player

Friend Module FFmpeg核心管理回归
    Friend Function 运行() As Integer
        Dim 原配置 = 设置.实例对象
        Try
            设置.实例对象 = New 设置()
            Dim 核心目录 = AppContext.BaseDirectory
            断言(FFmpeg核心管理.目录具有六件套(核心目录), "测试输出目录应包含同一套 FFmpeg 六件套")

            测能力表()
            测命名兼容与路径规范()
            测探针与启动解析(核心目录)

            Console.WriteLine("FFmpeg 核心管理回归通过。")
            Return 0
        Catch ex As Exception
            Console.Error.WriteLine(ex)
            Return 1
        Finally
            设置.实例对象 = 原配置
        End Try
    End Function

    Private Sub 测能力表()
        Dim 全部 = FFmpeg编码能力表.全部
        断言(全部.Count = 100, $"能力表应覆盖 100 种编码格式，实际 {全部.Count}")
        断言(全部.Where(Function(x) x.类别 = FFmpeg编码能力表.类别视频).Count() = 31, "视频编码应为 31 项")
        断言(全部.Where(Function(x) x.类别 = FFmpeg编码能力表.类别音频).Count() = 38, "音频编码应为 38 项")
        断言(全部.Where(Function(x) x.类别 = FFmpeg编码能力表.类别图片).Count() = 31, "图片编码应为 31 项")
        断言(全部.Select(Function(x) x.键).Distinct(StringComparer.OrdinalIgnoreCase).Count() = 100, "能力表编码键不能重复")
        Dim 请求行 = FFmpeg编码能力表.创建探针请求().Split(New Char() {ControlChars.Lf}, StringSplitOptions.RemoveEmptyEntries)
        断言(请求行.Count = 100 AndAlso 请求行.All(Function(行) 行.Split(ControlChars.Tab).Length = 4), "探针请求应为 100 行四列制表符文本")
        断言(请求行.Any(Function(行) 行.StartsWith("jxr" & ControlChars.Tab, StringComparison.OrdinalIgnoreCase)),
            "能力表必须包含 JPEG XR 编码项")
        断言(全部.Any(Function(x) x.键 = "prores" AndAlso x.类别 = FFmpeg编码能力表.类别视频), "能力表必须包含 Apple ProRes 视频编码项")
        断言(全部.Any(Function(x) x.键 = "apv" AndAlso x.类别 = FFmpeg编码能力表.类别视频), "能力表必须包含 APV 专业视频编码项")
        断言(全部.All(Function(x) Not x.键.StartsWith(".", StringComparison.Ordinal)), "能力项键不能是文件扩展名")
        断言(全部.All(Function(x) x.解码器候选.Count > 0), "每个编码项必须有解码器候选")
        断言(全部.All(Function(x) x.类别 = x.分组.类别), "每个编码项的媒体类别必须与所属分组一致")

        ' 分组必须覆盖全部条目，且相同族系成员落在同一组。
        Dim 分组键列表 = FFmpeg编码能力表.全部分组.Select(Function(g) g.键).ToList()
        断言(分组键列表.Distinct(StringComparer.OrdinalIgnoreCase).Count() = 分组键列表.Count, "分组键不能重复")
        断言(分组键列表.Count = 15, "能力表应为 7 个视频分组、1 个音频分组和 7 个图片分组，共 15 组")
        断言(分组键列表.All(Function(键) 全部.Any(Function(x) x.分组.键 = 键)), "每个分组都必须至少包含一个编码项")
        Dim 项键组 = 全部.ToDictionary(Function(x) x.键, Function(x) x.分组.键, StringComparer.OrdinalIgnoreCase)
        断言(项键组("h264") = FFmpeg编码能力表.分组主流MPEG.键 AndAlso
            项键组("hevc") = FFmpeg编码能力表.分组主流MPEG.键 AndAlso
            项键组("vvc") = FFmpeg编码能力表.分组主流MPEG.键, "H.264 / HEVC / VVC 应归入主流 MPEG 系")
        断言(项键组("av1") = FFmpeg编码能力表.分组AOM.键, "AV1 应归入 AOM 系")
        断言({"vp9", "vp8", "vp6", "vp6f", "theora"}.All(Function(键) 项键组(键) = FFmpeg编码能力表.分组传统VP.键), "VP 系（含 Theora）应归入同一分组")
        断言({"mpeg1video", "mpeg2video", "mpeg4", "msmpeg4v1", "msmpeg4v2", "msmpeg4v3", "h263", "flv"}.All(
            Function(键) 项键组(键) = FFmpeg编码能力表.分组传统MPEG.键), "MPEG-1/2/4、MS-MPEG4、H.263 与 FLV1 应归入传统 MPEG 系")
        断言(项键组("prores") = FFmpeg编码能力表.分组专业编码.键 AndAlso 项键组("apv") = FFmpeg编码能力表.分组专业编码.键,
            "ProRes 与 APV 应归入专业编码")
        断言(项键组("mjpeg") = FFmpeg编码能力表.分组MJPEG.键 AndAlso 项键组("mjpeg") <> FFmpeg编码能力表.分组专业编码.键,
            "MJPEG 应独立成组，不并入专业编码或其他编码组")
        断言({"rv10", "rv20", "rv30", "rv40", "rv60", "vc1", "wmv3", "wmv2", "wmv1", "msvideo1", "indeo3"}.All(
            Function(键) 项键组(键) = FFmpeg编码能力表.分组早期专有流媒体.键), "RealVideo 与 Windows Media 应归入早期专有流媒体")
        断言({"webp", "webp_anim", "avif", "heic", "heif_vvc"}.All(
            Function(键) 项键组(键) = FFmpeg编码能力表.分组WebPHEIF.键), "WebP / HEIC / AVIF 系应归入同一分组")
        断言({"jpeg", "jpegls", "jpeg2000", "jxl", "jxr"}.All(Function(键) 项键组(键) = FFmpeg编码能力表.分组JPEG.键), "JPEG 系应归入同一分组")
        断言(项键组("png") = FFmpeg编码能力表.分组PNG.键 AndAlso 项键组("apng") = FFmpeg编码能力表.分组PNG.键, "PNG 系应归入同一分组")
        断言(项键组("tiff") = FFmpeg编码能力表.分组TIFF位图.键, "TIFF 应归入 TIFF 与常见位图分组")
        Dim 不应显示 = {"dng", "cr2", "cr3", "nef", "arw", "orf", "rw2", "raf"}
        断言(全部.All(Function(x) Not 不应显示.Contains(x.键, StringComparer.OrdinalIgnoreCase) AndAlso
            Not x.名称.Contains("RAW", StringComparison.OrdinalIgnoreCase)), "RAW 图片由播放器自带处理，不应显示在能力详情中")
    End Sub

    Private Sub 测命名兼容与路径规范()
        断言(FFmpeg核心管理.是支持的核心文件名("avcodec.dll", "avcodec"), "兼容无后缀命名")
        断言(FFmpeg核心管理.是支持的核心文件名("avcodec-63.dll", "avcodec"), "兼容数字后缀命名")
        断言(FFmpeg核心管理.是支持的核心文件名("AVCODEC-7.DLL", "avcodec"), "命名匹配不区分大小写")
        断言(Not FFmpeg核心管理.是支持的核心文件名("avcodec-63-extra.dll", "avcodec"), "拒绝非数字后缀")
        断言(Not FFmpeg核心管理.是支持的核心文件名("libavcodec-63.dll", "avcodec"), "拒绝前缀不匹配的文件")
        断言(FFmpeg核心管理.规范目录("  """ & AppContext.BaseDirectory & """  ") =
            FFmpeg核心管理.规范目录(AppContext.BaseDirectory), "目录规范去掉引号和尾部分隔符")
    End Sub

    Private Sub 测探针与启动解析(核心目录 As String)
        Dim 检测 = FFmpeg核心管理.运行探针(核心目录, 全格式:=True)
        Console.WriteLine("探针结果：" & FFmpeg核心管理.检测概要(检测))
        If 检测.获取缺失项().Count > 0 Then
            Console.WriteLine("缺失项：" & String.Join(",", 检测.获取缺失项().Select(Function(x) x.名称)))
        End If
        断言(String.IsNullOrEmpty(检测.错误), "探针应正常返回：" & 检测.错误)
        断言(检测.ABI匹配, "六件套 ABI 应匹配")
        断言(检测.项目.Count = 100, "探针必须逐项返回 100 种编码格式")
        断言(检测.视频通过 = 31 AndAlso 检测.音频通过 = 38, "视频/音频编码应全部通过")
        Dim 允许缺失 = {"jxr"}
        断言(检测.获取缺失项().All(Function(x) 允许缺失.Contains(x.键, StringComparer.OrdinalIgnoreCase)),
            "除当前 Shared FFmpeg 没有的 JPEG XR 外不应缺项")
        断言(检测.完整 = (检测.获取缺失项().Count = 0), "完整标志与逐项结果一致")
        Assertion(检测.图片总数 = 31, "图片编码应为 31 项")
        Assertion(检测.视频总数 = 31 AndAlso 检测.音频总数 = 38, "视频/音频编码总数应为 31/38")
        Assertion(检测.项目.Any(Function(x) x.键 = "prores" AndAlso x.支持 AndAlso x.匹配解码器 = "prores"),
            "Apple ProRes 应按解码器注册结果判定为可用")
        Assertion(检测.项目.Any(Function(x) x.键 = "apv" AndAlso x.支持 AndAlso x.匹配解码器 = "apv"),
            "APV 应按解码器注册结果判定为可用")
        Assertion(检测.项目.Any(Function(x) x.键 = "h264" AndAlso x.支持 AndAlso x.匹配解码器 = "h264"),
            "H.264 应按解码器注册结果判定为可用")
        Assertion(检测.项目.Any(Function(x) x.键 = "jxr" AndAlso Not x.支持 AndAlso x.缺失解码器),
            "JPEG XR 应因缺少解码器判定为缺失")

        Dim 自动 = FFmpeg核心管理.解析自动核心()
        断言(String.IsNullOrEmpty(自动.错误), "自动解析应成功：" & 自动.错误)
        断言(Not 自动.手动, "自动解析不应标记为手动")
        断言(FFmpeg核心管理.规范目录(自动.目录) = FFmpeg核心管理.规范目录(核心目录),
            $"自动解析应命中 exe 同目录，实际 {自动.目录}")

        设置.实例对象.FFmpeg手动目录 = 核心目录
        设置.实例对象.FFmpeg手动核心检测记录 = Nothing
        Dim 第一次 = FFmpeg核心管理.解析启动核心()
        断言(第一次.手动 AndAlso 第一次.检测 IsNot Nothing, "手动解析必须执行探针")
        断言(String.IsNullOrEmpty(第一次.错误), "手动解析不应报错：" & 第一次.错误)
        断言(第一次.检测.项目.Count = 100, "手动解析记录包含全部 100 种编码格式")
        断言(String.IsNullOrEmpty(第一次.错误), "不完整核心的手动解析不应报错：" & 第一次.错误)
        ' 不完整核心直接接受，不再要求二次确认或强制确认标记。
        Dim 不完整记录 As New FFmpeg能力检测结果 With {
            .目录 = FFmpeg核心管理.规范目录(核心目录),
            .指纹 = FFmpeg核心管理.计算目录指纹(核心目录),
            .ABI匹配 = True,
            .完整 = False,
            .项目 = New List(Of FFmpeg能力项结果)()
        }
        For Each 项 In 第一次.检测.项目
            不完整记录.项目.Add(New FFmpeg能力项结果 With {
                .键 = 项.键, .名称 = 项.名称, .类别 = 项.类别,
                .支持 = 项.支持, .缺失解码器 = 项.缺失解码器, .匹配解码器 = 项.匹配解码器
            })
        Next
        设置.实例对象.FFmpeg手动核心检测记录 = 不完整记录
        Dim 复用不完整 = FFmpeg核心管理.解析启动核心()
        断言(String.IsNullOrEmpty(复用不完整.错误) AndAlso 复用不完整.检测 IsNot Nothing AndAlso
            Not 复用不完整.检测.完整, "不完整核心缓存应直接启动，不要求确认")

        ' 旧缓存项数不足时必须静默重检并直接返回结果，不阻塞启动、不要求确认。
        Dim 迁移记录 As New FFmpeg能力检测结果 With {
            .目录 = FFmpeg核心管理.规范目录(核心目录),
            .指纹 = FFmpeg核心管理.计算目录指纹(核心目录),
            .ABI匹配 = True,
            .完整 = False,
            .项目 = New List(Of FFmpeg能力项结果)()
        }
        设置.实例对象.FFmpeg手动目录 = 核心目录
        设置.实例对象.FFmpeg手动核心检测记录 = 迁移记录
        Dim 迁移 = FFmpeg核心管理.解析启动核心()
        断言(String.IsNullOrEmpty(迁移.错误), "迁移重检不应报错：" & 迁移.错误)
        断言(迁移.检测 IsNot Nothing AndAlso 迁移.检测.项目.Count = 100, "迁移后应刷新为 100 项新检测结果")
        设置.实例对象.FFmpeg手动核心检测记录 = 迁移.检测

        ' 三种显式来源：软件同目录 / 系统变量 / 手动目录。
        设置.实例对象.FFmpeg核心来源 = FFmpeg核心管理.核心来源软件同目录
        设置.实例对象.FFmpeg手动目录 = ""
        设置.实例对象.FFmpeg系统变量目录 = ""
        设置.实例对象.FFmpeg手动核心检测记录 = Nothing
        Dim 同目录解析 = FFmpeg核心管理.解析启动核心()
        断言(String.IsNullOrEmpty(同目录解析.错误), "软件同目录来源应可解析：" & 同目录解析.错误)
        断言(Not 同目录解析.手动, "软件同目录来源不属于手动目录")
        断言(FFmpeg核心管理.规范目录(同目录解析.目录) = FFmpeg核心管理.规范目录(核心目录),
            $"软件同目录应解析到 exe 同目录，实际 {同目录解析.目录}")
        Dim 同目录检测 = FFmpeg核心管理.运行探针(核心目录, 全格式:=True)

        设置.实例对象.FFmpeg核心来源 = FFmpeg核心管理.核心来源系统变量
        设置.实例对象.FFmpeg系统变量目录 = 核心目录
        Dim 系统解析 = FFmpeg核心管理.解析启动核心()
        断言(String.IsNullOrEmpty(系统解析.错误), "系统变量来源应可解析：" & 系统解析.错误)
        断言(Not 系统解析.手动, "系统变量来源不属于手动目录")
        断言(FFmpeg核心管理.规范目录(系统解析.目录) = FFmpeg核心管理.规范目录(核心目录),
            $"系统变量指定目录应被使用，实际 {系统解析.目录}")

        设置.实例对象.FFmpeg核心来源 = FFmpeg核心管理.核心来源手动目录
        设置.实例对象.FFmpeg手动目录 = 核心目录
        设置.实例对象.FFmpeg系统变量目录 = ""
        设置.实例对象.FFmpeg手动核心检测记录 = 迁移.检测
        断言(FFmpeg核心管理.获取核心来源(设置.实例对象) = FFmpeg核心管理.核心来源手动目录, "手动目录来源应被识别")

        Using 容器 As New Panel With {.Size = New Drawing.Size(624, 461)}
            Using 页面 As New Form设置_FFmpeg管理 With {.TopLevel = False, .Parent = 容器, .Dock = DockStyle.Fill, .Visible = True, .自动检测 = False}
                页面.初始化页面()
                断言(页面.当前绑定来源 = FFmpeg核心管理.核心来源手动目录, "已绑定手动目录时设置页回显手动目录来源")
                断言(页面.包含条目(核心目录, "软件同目录"), "列表必须包含软件同目录选项")
                断言(页面.包含条目(核心目录, "自定义目录"), "列表必须包含自定义目录选项")
                断言(页面.条目能力文本(核心目录).Contains("视频 31/31"), "右侧能力列显示编码能力统计")
                断言(页面.条目状态文本(核心目录).Contains("已绑定") OrElse 页面.条目状态文本(核心目录).Contains("当前"),
                    "已绑定条目标注绑定状态")
                断言(Not 页面.条目状态文本(核心目录).Contains("确认"), "不完整核心状态不应要求确认")
                设置.实例对象.FFmpeg核心来源 = FFmpeg核心管理.核心来源默认
                设置.实例对象.FFmpeg手动目录 = ""
                设置.实例对象.FFmpeg手动核心检测记录 = Nothing
                页面.初始化页面()
                断言(页面.当前绑定来源 = FFmpeg核心管理.核心来源默认, "未显式指定来源时设置页回显默认自动")
                断言(页面.包含条目(核心目录, "软件同目录"), "默认自动时仍列出软件同目录选项")
            End Using
        End Using

        ' 二级能力详情窗口必须完整列出 100 项编码格式。
        Using 容器 As New Panel With {.Size = New Drawing.Size(780, 540)}
            Using 详情 As New FormFFmpeg能力详情(核心目录, 同目录检测.FFmpeg版本, "软件同目录", 同目录检测) With
                {.TopLevel = False, .Parent = 容器, .Dock = DockStyle.Fill, .Visible = True}
                详情.应用检测结果(同目录检测)
                断言(详情.列表项数 = 100, $"二级能力详情窗口必须逐项列出 100 种编码格式，实际 {详情.列表项数}")
                断言(详情.摘要文本.Contains("视频 31/31"), "二级能力详情摘要显示视频编码统计")
            End Using
        End Using
    End Sub

    Private Sub 断言(条件 As Boolean, 说明 As String)
        If Not 条件 Then Throw New InvalidOperationException("断言失败：" & 说明)
    End Sub

    Private Sub Assertion(条件 As Boolean, 说明 As String)
        断言(条件, 说明)
    End Sub
End Module
