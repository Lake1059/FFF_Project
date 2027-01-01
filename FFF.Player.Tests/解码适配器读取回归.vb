Imports System
Imports System.Collections.Generic
Imports System.Diagnostics
Imports System.Drawing
Imports System.IO
Imports System.Linq
Imports System.Runtime.InteropServices
Imports System.Text.Json
Imports System.Threading
Imports System.Windows.Forms
Imports FFF.Player

''' <summary>
''' 信息层"视频"行显卡名的整条链路回归：内核 FFF3FP_GetDecodeAdapterInfo（追加导出）
''' → 播放器会话.实际解码适配器索引 → GPU解码设备.按索引名称（与设置页同一份枚举）。
''' <para>用真实样片跑一次解码。本机确实不能硬解时（远程会话 / 无可用适配器）只断言
''' "软解不得报显卡"，不判失败 —— 那正是宿主要退化成的样子。</para>
''' 跑法：FFF.Player.Tests.exe --decode-adapter-readback-regression
''' </summary>
Friend Module 解码适配器读取回归

    ' 样片相对仓库的固定位置。x64 与非 x64 输出布局的层级不同，逐级向上找 samples，
    ' 避免路径漂移后这项回归悄悄失效。
    Private Const 仓内样片相对路径 As String = "samples\media\vfr\12a_vfr_25then60.mp4"
    ' 运行时自合成样片所在的临时目录；退出时清理，不写进仓库。
    Private 临时样片目录 As String = Nothing

    Private Function 定位仓内样片() As String
        Dim 目录 As New DirectoryInfo(AppContext.BaseDirectory)
        Do While 目录 IsNot Nothing
            Dim 候选 = Path.Combine(目录.FullName, 仓内样片相对路径)
            If File.Exists(候选) Then Return 候选
            目录 = 目录.Parent
        Loop
        Return Path.GetFullPath(Path.Combine(
            AppContext.BaseDirectory, "..\..\..\..\..\..\", 仓内样片相对路径))
    End Function

    ' 解析可用的 ffmpeg.exe：先查 PATH，再查指定依赖根、工作树默认根与常见安装位置。
    ' 找不到返回 Nothing，由调用方按 SKIP 处理，不伪造通过、也不硬红。
    Private Function 解析FFmpeg() As String
        Dim 名称 = If(Environment.OSVersion.Platform = PlatformID.Win32NT, "ffmpeg.exe", "ffmpeg")
        For Each 路径 In If(Environment.GetEnvironmentVariable("PATH"), "").Split(Path.PathSeparator,
                StringSplitOptions.RemoveEmptyEntries)
            Dim 候选 = Path.Combine(路径.Trim(), 名称)
            If File.Exists(候选) Then Return 候选
        Next
        Dim 指定依赖根 = Environment.GetEnvironmentVariable("FFF_NATIVE_DEPENDENCY_ROOT")
        If Not String.IsNullOrWhiteSpace(指定依赖根) Then
            For Each 子 In {"ffmpeg\bin\x64", "ffmpeg\bin"}
                Dim 候选 = Path.Combine(指定依赖根, 子, 名称)
                If File.Exists(候选) Then Return 候选
            Next
        End If
        Dim 目录 As New DirectoryInfo(AppContext.BaseDirectory)
        Do While 目录 IsNot Nothing
            For Each 子 In {".deps\native\ffmpeg\bin\x64", ".deps\native\ffmpeg\bin"}
                Dim 候选 = Path.Combine(目录.FullName, 子, 名称)
                If File.Exists(候选) Then Return 候选
            Next
            目录 = 目录.Parent
        Loop
        For Each 候选 In {"C:\PLAN\FFmpeg\ffmpeg.exe", "C:\FFmpeg\bin\ffmpeg.exe", "C:\FFmpeg\ffmpeg.exe"}
            If File.Exists(候选) Then Return 候选
        Next
        Return Nothing
    End Function

    ' 用 lavfi 合成真正的变帧率片段：前 1s 25fps，后 1s 60fps，H.264/yuv420p，
    ' -fps_mode vfr（旧构建回退 -vsync vfr）保留混合帧率时间戳。产物只落 %TEMP%。
    Private Function 合成VFR样片(ffmpeg As String, 输出路径 As String) As Boolean
        Dim 基础参数 As New List(Of String) From {
            "-y", "-hide_banner", "-loglevel", "error",
            "-f", "lavfi", "-i", "testsrc2=size=320x180:rate=25:duration=1",
            "-f", "lavfi", "-i", "testsrc2=size=320x180:rate=60:duration=1",
            "-filter_complex", "[0:v][1:v]concat=n=2:v=1:a=0[v]",
            "-map", "[v]", "-c:v", "libx264", "-pix_fmt", "yuv420p"
        }
        Dim 同步选项组 As New List(Of String()) From {
            New String() {"-fps_mode", "vfr"},
            New String() {"-vsync", "vfr"}
        }
        For Each 同步选项 In 同步选项组
            Dim 参数 As New List(Of String)(基础参数)
            参数.AddRange(同步选项)
            参数.Add("-video_track_timescale")
            参数.Add("90000")
            参数.Add(输出路径)
            Using 进程 As New Process()
                进程.StartInfo.FileName = ffmpeg
                ' 路径参数（输出样片，可能落在含空格的 TEMP / 用户名目录）必须加引号，
                ' 否则 ffmpeg 命令行在空格处被截断。
                进程.StartInfo.Arguments = String.Join(" ", 参数.Select(AddressOf 加命令行引号))
                进程.StartInfo.UseShellExecute = False
                进程.StartInfo.RedirectStandardError = True
                进程.StartInfo.CreateNoWindow = True
                进程.Start()
                Dim 错误 = 进程.StandardError.ReadToEnd()
                If Not 进程.WaitForExit(60000) Then
                    Try
                        进程.Kill()
                    Catch
                    End Try
                End If
                If 进程.ExitCode = 0 AndAlso File.Exists(输出路径) AndAlso New FileInfo(输出路径).Length > 0 Then
                    Return True
                End If
                If Not String.IsNullOrWhiteSpace(错误) Then Console.WriteLine("      ffmpeg 输出：" & 错误.Trim())
            End Using
        Next
        Return False
    End Function

    ' 命令行参数转义：含空格或双引号的参数整体包双引号，内部双引号按命令行约定翻倍。
    Private Function 加命令行引号(参数 As String) As String
        Const 引号 As Char = ChrW(34)
        If 参数 Is Nothing Then Return String.Empty
        If 参数.Contains(" "c) OrElse 参数.Contains(引号) Then
            Return 引号 & 参数.Replace(引号, 引号 & 引号) & 引号
        End If
        Return 参数
    End Function

    Friend Function 运行() As Integer
        Dim 用例数 As Integer
        Dim 失败数 As Integer
        Dim 窗体 As New Form()
        Dim 会话 As 播放器会话 = Nothing
        Try
            ' 1) ABI：结构必须与内核 FFF3FPDecodeAdapterInfo 同宽（2×UInteger + Integer +
            '    UInteger = 16 字节）。尺寸不符时内核会拒收，宿主只能显示 "GPU"。
            检查("解码适配器结构 16 字节",
                Marshal.SizeOf(Of 原生解码适配器信息)() = 16, 用例数, 失败数)
            ' I/O 2.0 ABI：原生IO选项 必须与内核 FFF3FPIoOptions 同宽同偏移
            ' （32 字节；6×UInteger @0/4/8/12/16/20 + ULong @24）。
            检查("IO 选项结构 32 字节",
                Marshal.SizeOf(Of 原生IO选项)() = 32, 用例数, 失败数)
            检查IO偏移("IO 选项.size 偏移 0", "大小", 0, 用例数, 失败数)
            检查IO偏移("IO 选项.version 偏移 4", "版本", 4, 用例数, 失败数)
            检查IO偏移("IO 选项.flags 偏移 8", "标志", 8, 用例数, 失败数)
            检查IO偏移("IO 选项.readIdleTimeoutMs 偏移 12", "空闲读取超时Ms", 12, 用例数, 失败数)
            检查IO偏移("IO 选项.openDeadlineMs 偏移 16", "打开期限Ms", 16, 用例数, 失败数)
            检查IO偏移("IO 选项.seekDeadlineMs 偏移 20", "定位期限Ms", 20, 用例数, 失败数)
            检查IO偏移("IO 选项.maxBytesInFlight 偏移 24", "飞行最大字节数", 24, 用例数, 失败数)
            检查("IO 选项.flags 位掩码与内核一致",
                播放器原生接口.IO选项允许网络 = 1UI AndAlso
                播放器原生接口.IO选项正确性优先 = 2UI AndAlso
                播放器原生接口.IO选项允许重连 = 4UI AndAlso
                播放器原生接口.IO选项允许降级 = 8UI AndAlso
                播放器原生接口.IO选项允许RTSP_UDP回退 = 16UI, 用例数, 失败数)
            测旧键JSON兼容(用例数, 失败数)
            检查("当前内核导出解码适配器查询", 播放器原生接口.支持解码适配器查询, 用例数, 失败数)
            ' 2) 负索引永远不编造名字：信息层据此退回只显示 "GPU"。
            检查("负索引不返回名称", GPU解码设备.按索引名称(-1) = String.Empty, 用例数, 失败数)

            ' 样片来源：优先仓内 VFR 样片；仓内缺失时用 ffmpeg 在 %TEMP% 现场合成 25→60fps 片段。
            ' 两者都不可用时按带证据的 SKIP（退出码 3）结束，不伪造通过、也不硬判失败。
            Dim 样片路径 = 定位仓内样片()
            If Not File.Exists(样片路径) Then
                Dim ffmpeg = 解析FFmpeg()
                If ffmpeg Is Nothing Then
                    Console.WriteLine("SKIP: 缺 ffmpeg 且仓内无样片")
                    Console.WriteLine("      已检索仓内 " & 仓内样片相对路径 & "，以及 PATH / .deps\native\ffmpeg\bin\x64 / 常见安装目录下的 ffmpeg.exe，均未命中。")
                    Console.WriteLine("      环境证据：BaseDirectory=" & AppContext.BaseDirectory)
                    Return 3
                End If
                临时样片目录 = Path.Combine(Path.GetTempPath(), "FFF3FP-VFR-" & Guid.NewGuid().ToString("N"))
                Directory.CreateDirectory(临时样片目录)
                样片路径 = Path.Combine(临时样片目录, "vfr_25then60.mp4")
                If Not 合成VFR样片(ffmpeg, 样片路径) Then
                    Console.WriteLine("SKIP: ffmpeg 合成 VFR 样片失败（见上方 ffmpeg 日志），仓内亦无样片。")
                    Console.WriteLine("      环境证据：ffmpeg=" & ffmpeg & " BaseDirectory=" & AppContext.BaseDirectory)
                    Return 3
                End If
                Console.WriteLine("      样片来源：ffmpeg 现场合成（25fps 段 + 60fps 段，VFR） -> " & 样片路径)
            End If

            检查("样片存在", File.Exists(样片路径), 用例数, 失败数)
            If Not File.Exists(样片路径) Then Return 汇总(用例数, 失败数)

            ' 排查用：设置页与信息层看到的就是这份枚举，先把它原样打出来。
            For Each 设备 In GPU解码设备.枚举()
                Console.WriteLine($"      枚举 #{设备.索引} {设备.名称} [{设备.标识}]")
            Next

            窗体.Text = "decode adapter readback"
            窗体.ShowInTaskbar = False
            窗体.StartPosition = FormStartPosition.Manual
            ' 放到屏幕外：回归要真窗口句柄才能建交换链，但不必让调试者眼前闪一个播放器。
            窗体.Location = New Point(-2400, 0)
            窗体.Width = 320
            窗体.Height = 180
            窗体.Show()
            Application.DoEvents()

            Dim 配置 As New 播放器配置 With {
                .输出窗口句柄 = 窗体.Handle,
                .解码器 = 解码模式.GPU,
                .色彩模式 = 色彩输出模式.映射到SDR
            }
            会话 = New 播放器会话(配置)
            会话.打开(样片路径)
            ' Open 只把"用户请求 GPU"写进快照；解码器是在 worker 上随后才打开的。
            ' 这里必须等到**内核真报出落点**（索引 >= 0），或落定为软解，才能断言。
            Dim 截止 = Environment.TickCount64 + 10000
            Dim 已落定 = False
            Do
                Application.DoEvents()
                Thread.Sleep(50)
                If 会话.当前快照.解码器 = 解码模式.CPU Then
                    已落定 = True
                    Exit Do
                End If
                If 会话.实际解码适配器索引() >= 0 Then
                    已落定 = True
                    Exit Do
                End If
            Loop While Environment.TickCount64 < 截止
            ' 让首帧真正解出来、present 跑起来后再读一次。
            Thread.Sleep(300)
            Application.DoEvents()
            If Not 已落定 Then Console.WriteLine("      WARN 等待解码适配器落定超时（10s）")

            Dim 快照 = 会话.当前快照
            Dim 索引 = 会话.实际解码适配器索引()
            Dim 句柄 = TryCast(GetType(播放器会话).GetField("句柄",
                System.Reflection.BindingFlags.NonPublic Or System.Reflection.BindingFlags.Instance).
                GetValue(会话), 播放器原生句柄)
            Dim 原生 = 播放器原生接口.读取解码适配器(句柄)
            If 原生.HasValue Then
                Console.WriteLine($"      RAW hardware={原生.Value.硬件解码} adapterIndex={原生.Value.适配器索引} snapshot={快照.解码器}")
            Else
                Console.WriteLine($"      RAW 读取失败 snapshot={快照.解码器}")
            End If
            If 快照.解码器 = 解码模式.GPU Then
                检查("硬解时内核回报有效适配器索引", 索引 >= 0, 用例数, 失败数)
                Dim 名称 = GPU解码设备.按索引名称(索引)
                检查($"索引 {索引} 解析出非空显卡名", Not String.IsNullOrWhiteSpace(名称), 用例数, 失败数)
                Console.WriteLine($"      解码 GPU = #{索引} · {名称}")
            Else
                ' 软解（无可用硬解适配器 / 远程会话）：内核必须回 hardware = 0，宿主归一成 -1，
                ' 信息层此时只显示 "CPU"。这里绝不能"猜一张卡"。
                检查("软解时索引归一为 -1", 索引 = -1, 用例数, 失败数)
                Console.WriteLine("      NOTE 本机当前无法硬解此样片，已跳过显卡名断言")
            End If
        Catch ex As Exception
            失败数 += 1
            Console.WriteLine("FAIL  解码适配器读取回归抛出异常：" & ex.GetType().Name & " - " & ex.Message)
        Finally
            Try
                ' 播放器会话 显式实现 IDisposable（Dispose 不是 Public 成员），只能经接口释放。
                If 会话 IsNot Nothing Then CType(会话, IDisposable).Dispose()
            Catch
            End Try
            Try
                窗体.Close()
                Application.DoEvents()
                窗体.Dispose()
            Catch
            End Try
            Try
                ' 清理运行时自合成的临时样片，不把媒体产物留在仓库。
                If Not String.IsNullOrEmpty(临时样片目录) AndAlso Directory.Exists(临时样片目录) Then
                    Directory.Delete(临时样片目录, True)
                End If
            Catch
            End Try
        End Try
        Return 汇总(用例数, 失败数)
    End Function

    Private Function 汇总(用例数 As Integer, 失败数 As Integer) As Integer
        Console.WriteLine()
        Console.WriteLine($"解码适配器读取回归：{用例数} 条，失败 {失败数} 条")
        Return If(失败数 = 0, 0, 1)
    End Function

    Private Sub 检查(名称 As String, 条件 As Boolean, ByRef 用例数 As Integer, ByRef 失败数 As Integer)
        用例数 += 1
        If 条件 Then
            Console.WriteLine("ok    " & 名称)
        Else
            失败数 += 1
            Console.WriteLine("FAIL  " & 名称)
        End If
    End Sub

    Private Sub 检查IO偏移(名称 As String, 字段 As String, 预期偏移 As Integer,
        ByRef 用例数 As Integer, ByRef 失败数 As Integer)
        Dim 实际 = CInt(Marshal.OffsetOf(Of 原生IO选项)(字段))
        检查(名称 & $"（实际 {实际}）", 实际 = 预期偏移, 用例数, 失败数)
    End Sub

    ' P2 JSON 旧键兼容：只带旧 hdrDp* 键的流信息，回填后落到新 reserved* 属性；
    ' 重新序列化只写新键，旧键不出现在输出里。
    Private Sub 测旧键JSON兼容(ByRef 用例数 As Integer, ByRef 失败数 As Integer)
        Const 旧JSON = "{""streams"":[{""index"":0,""type"":""video"",""hdrDpProfile"":7," &
            """hdrDpLevel"":3,""hdrDpMetadata"":true,""hdrDpEnhancementLayer"":""EL""}]}"
        Dim 信息 = JsonSerializer.Deserialize(Of 媒体信息)(旧JSON)
        媒体流信息.回填旧版保留键(信息, 旧JSON)
        Dim 流 = 信息.流.FirstOrDefault()
        检查("旧键 hdrDpProfile 回填到 reservedHdrProfile",
            流 IsNot Nothing AndAlso 流.保留HDR配置档次 = 7, 用例数, 失败数)
        检查("旧键 hdrDpLevel 回填到 reservedHdrLevel",
            流 IsNot Nothing AndAlso 流.保留HDR级别 = 3, 用例数, 失败数)
        检查("旧键 hdrDpMetadata 回填到 reservedHdrMetadata",
            流 IsNot Nothing AndAlso 流.有保留HDR元数据, 用例数, 失败数)
        检查("旧键 hdrDpEnhancementLayer 回填到 reservedEnhancementLayer",
            流 IsNot Nothing AndAlso 流.保留增强层 = "EL", 用例数, 失败数)
        Dim 回写 = JsonSerializer.Serialize(信息)
        检查("回写不含旧键 hdrDpProfile", Not 回写.Contains("hdrDpProfile"), 用例数, 失败数)
        检查("回写不含旧键 hdrDpEnhancementLayer",
            Not 回写.Contains("hdrDpEnhancementLayer"), 用例数, 失败数)
        检查("回写包含新键 reservedHdrProfile", 回写.Contains("reservedHdrProfile"), 用例数, 失败数)
    End Sub
End Module
