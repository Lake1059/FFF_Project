Imports System.Collections.Concurrent
Imports System.Diagnostics
Imports System.IO
Imports System.Text
Imports System.Text.Json
Imports System.Threading

''' <summary>
''' AI 字幕管道：宿主侧 worker 进程管理 + tap 取数搬运（stdin/stdout 协议）。
''' 协议与 worker 内部逻辑见 docs/ai-subtitles/IMPLEMENTATION_ANALYSIS.md §6；
''' 本类型只负责"帧从内核环流到 worker、结果从 worker 流到状态机"。
'''
''' 三条线程边界（§8）：
'''   * pump 线程：ReadAudioTap → 写 stdin。禁碰 UI、禁碰状态机；
'''   * result 线程：读 stdout → 解析 → 状态机.提交结果。禁碰 UI；
'''   * 排空子进程的标准错误流，避免子进程阻塞。
''' worker 进程自身只做转换与推理，没有任何反压播放器的能力——播放侧唯一的
''' 代价是 ring 满时 drop-oldest（内核行为，见 FFF.Player.AudioTap.h）。
'''
''' 生命周期铁律：<see cref="停止"/> 必须在播放器句柄销毁前调用（控制器关媒体/
''' 停播/切文件/退出四条路径都走它）；pump 每轮都重新向 <see cref="句柄提供器"/>
''' 要句柄，销毁后自然退出，不存在悬空解引用。
'''
''' Python 运行时：实验分支不内置 Python，要求独立 venv（README 写明依赖组合）。
''' worker 缺失/启动失败/中途死亡 → 字幕功能关闭，**播放不受任何影响**。
''' </summary>
Friend NotInheritable Class Ai字幕管道
    Implements IDisposable

    ' 优雅退出只值这么点等待：worker 主循环阻塞在 read_exact(stdin) 上，关 stdin
    ' 即 EOF，正常几十毫秒内自己退出。超过这个窗口还没走，只可能是正卡在一窗推理
    ' 里 —— 那是"追不上画面"的状态，再等也不会变好，而这段等待发生在 UI 线程
    ' （菜单改设置 / 设置页下拉 / 切文件），直接表现为消息泵停转。原值 2000 ms
    ' 曾让一次下拉最长冻 2 秒（P1，2026-11-02 审查定案）；压到 500 ms 后照样 Kill。
    Private Const 停止等待毫秒 As Integer = 500
    Private Const 初始缓冲字节 As Integer = 1 << 20        ' 1 MiB：5.1×1024 帧块仅 24 KiB
    Private Const 空转睡眠毫秒 As Integer = 1

    Private ReadOnly 句柄提供器 As Func(Of 播放器原生句柄)
    Private ReadOnly 状态机 As Ai字幕状态机

    Private ReadOnly 锁 As New Object()
    Private _进程 As Process = Nothing
    Private _pump线程 As Thread = Nothing
    Private _result线程 As Thread = Nothing
    ' 结果线程代次：每停一次/每启一次 worker 就 +1。旧结果线程的收尾（Finally 里
    ' 置"worker 已退出"）只允许在代次未变时生效——重启时旧线程可能在进程退场后
    ' 很久才 unwind，迟到的置位会把新 worker 的每一条结果全部丢掉，字幕从此永久
    ' 沉默且日志无任何异常（停止再播 / 改设置重启的现场，2026-10-25 实机复盘）。
    Private _结果线程代 As Integer = 0
    Private _停止事件 As New ManualResetEventSlim(False)
    Private _已释放 As Boolean = False
    Private _推理设备 As String = ""
    Private _推理忙 As Integer
    Private _推理开始 As Long
    Private _指定后端 As String = ""

    Public Function 性能文本(呈现延迟 As Double) As String
        If Not 运行中 Then Return String.Empty
        Dim 设备 = Volatile.Read(_推理设备)
        Dim 状态 = If(设备 = "", "加载模型", If(Volatile.Read(_推理忙) <> 0, "正在推理", "当前闲置"))
        Dim 延迟 = If(呈现延迟 >= 0, $"{呈现延迟:0} ms", "—")
        Return $"AI 字幕   {If(设备 = "", "—", 设备)}   {状态}   {延迟}"
    End Function


    ' 语言闸门丢弃计数：只有 result 线程读写，不需要锁。
    ' 限流是为了"整片语言都不符"时别每 5s 刷一行日志（2MB 上限撑不住长期挂机）。

    ' worker warning（模型不认音频端点、设备回落）的用户可见通道：result 线程
    ' 触发，按文案去重后交宿主提示（信息图层）。每条不同的 warning 首见必显——
    ' 启动批里"设备回落"之后紧跟着"音频端点探测失败"（换错模型的核心场景），
    ' 一刀切 30s 限流会把第二条吞掉；同一条重复才按 30s 收，防持续 warning
    ' 把提示通道刷爆（与语言闸门同一套路）。
    Private ReadOnly _提示 As Action(Of String)
    Private _上次警告文本 As String = String.Empty
    Private _上次警告计时 As Long = 0L

    Public Sub New(句柄提供器 As Func(Of 播放器原生句柄), 状态机 As Ai字幕状态机,
                   Optional 提示 As Action(Of String) = Nothing)
        Me.句柄提供器 =句柄提供器
        Me.状态机 = 状态机
        Me._提示 = 提示
    End Sub

    ''' <summary>worker 是否在运行。</summary>
    Public ReadOnly Property 运行中 As Boolean
        Get
            SyncLock 锁
                Return _进程 IsNot Nothing AndAlso Not _进程.HasExited
            End SyncLock
        End Get
    End Property

    ''' <summary>
    ''' 启动 worker 并开泵。已在运行则直接返回 True。
    ''' </summary>
    ''' <param name="配置">已校验通过的扩展包；worker / python / 模型目录全在里面。</param>
    ''' <param name="窗口覆盖">大于 0 时覆盖包清单的窗口秒；否则跟随清单。</param>
    ''' <param name="步长覆盖">大于 0 时覆盖包清单的步长秒；否则跟随清单（仍会压到不超过窗口）。</param>
    ''' <param name="后端">推理后端（Ai字幕推理档 的标识：auto / cpu / cuda / dml /
    ''' ov-cpu / ov-gpu / ov-npu）。设备维只决定下拉列出什么，真正传参的就是它；
    ''' 加载失败与金样本自检全部在 worker 进程内完成。</param>
    ''' <param name="语言">字幕语言标识（zh/en/…）或 auto，串到 worker 的 --language。</param>
    ''' <param name="模型档">模型档名（清单 models 的键）。空或未命中 = 默认档。</param>
    ''' <param name="线程数">推理线程数。0 = 交给 worker 取 min(6, 核数)。</param>
    Public Function 启动(配置 As Ai字幕包配置, 窗口覆盖 As Double, 步长覆盖 As Double,
                       后端 As String,
                        Optional 语言 As String = "",
                        Optional 模型档 As String = "",
                        Optional 线程数 As Integer = 0,
                        Optional 双语 As String = "") As Boolean
        If _已释放 Then Return False
        If 配置 Is Nothing Then Return False
        Dim 脚本 = Ai字幕包.生效Worker脚本(配置)
        If String.IsNullOrWhiteSpace(脚本) OrElse Not IO.File.Exists(脚本) Then
            Return False
        End If
        Dim 窗口秒 = If(窗口覆盖 > 0, 窗口覆盖, 配置.窗口秒)
        Dim 步长秒 = If(步长覆盖 > 0, 步长覆盖, 配置.步长秒)
        ' 步长大于窗口会在窗口之间留下音频空洞，这里再压一次（包与覆盖各自都已校过，但两者组合时可能出现）。
        If 步长秒 > 窗口秒 Then 步长秒 = 窗口秒
        ' worker 的 --model-dir 直接就是模型目录：sherpa-onnx 按固定文件名找
        ' conv_frontend.onnx / encoder.onnx / decoder.onnx / tokenizer/。不再有
        ' --model / --mmproj 两个独立路径，也不再需要临时目录 —— 音频以 numpy
        ' 数组进推理、不落盘（2026-10-23「系统临时目录整个不可用导致字幕全白」
        ' 那个坑随 wav 文件一起消失了）。
        Dim 模型目录 = 配置.模型目录
        Dim 档说明 = "默认档"
        If Not String.IsNullOrWhiteSpace(模型档) Then
            Dim 档命中 As Boolean
            Dim 档 = 配置.取模型档(模型档, 档命中)
            If 档命中 AndAlso Not String.IsNullOrWhiteSpace(档.模型目录) Then
                模型目录 = 档.模型目录
                档说明 = 档.档名
            Else
                档说明 = $"默认档（{模型档} 不在本包内，已回落）"
            End If
        End If
        ' 宿主侧已经按「设备 × 后端」解析成一个标识，这里只做一次防御性归位：
        ' 空串当 auto，大小写拉平。真实的设备探测与降档都在 worker 里。
        Dim 推理档 = If(String.IsNullOrWhiteSpace(后端), Ai字幕推理档.后端自动,
                        后端.Trim().ToLowerInvariant())
        SyncLock 锁
            If _进程 IsNot Nothing AndAlso Not _进程.HasExited Then Return True
            _进程?.Dispose()
            _进程 = Nothing
            ' 合并裁定（forkfb/prbranch 3e0b27d / cf7b6c6）：llama 版的模型目录推导与
            ' 临时目录探测不适用于 sherpa 版 —— 音频以 numpy 进推理不落盘，worker
            ' 没有 --tmp-dir 参数；探测反而正是 cf7b6c6 要消掉的噪声源。代次 gate
            ' （_结果线程代）已随自动合并进入本文件，那个才是两边都要的修复。
            _停止事件.Reset()
            Dim 启动信息 As New ProcessStartInfo With {
                .FileName = If(String.IsNullOrWhiteSpace(配置.Python), "python", 配置.Python),
                .UseShellExecute = False,
                .CreateNoWindow = True,
                .RedirectStandardInput = True,
                .RedirectStandardOutput = True,
                .RedirectStandardError = True,
                .StandardOutputEncoding = Encoding.UTF8,
                .StandardErrorEncoding = Encoding.UTF8,
                .WindowStyle = ProcessWindowStyle.Hidden
            }
            启动信息.ArgumentList.Add("-B")
            启动信息.ArgumentList.Add(脚本)
            启动信息.ArgumentList.Add("--model-dir")
            启动信息.ArgumentList.Add(模型目录)
            启动信息.ArgumentList.Add("--window")
            启动信息.ArgumentList.Add(窗口秒.ToString("0.###", Globalization.CultureInfo.InvariantCulture))
            启动信息.ArgumentList.Add("--step")
            启动信息.ArgumentList.Add(步长秒.ToString("0.###", Globalization.CultureInfo.InvariantCulture))
            启动信息.ArgumentList.Add("--device")
            启动信息.ArgumentList.Add(推理档)
            ' llama 引擎的原生运行时（llama-server.exe）由清单指定。worker 拿不到它
            ' 就只能猜 runtime/vulkan —— 包作者把运行时放到别处时猜错，报错会很难懂。
            启动信息.ArgumentList.Add("--engine")
            启动信息.ArgumentList.Add(配置.引擎)
            If Not String.IsNullOrWhiteSpace(配置.运行时目录) Then
                启动信息.ArgumentList.Add("--runtime-dir")
                启动信息.ArgumentList.Add(配置.运行时目录)
            End If
            ' auto 也显式传：让 worker 日志里能看出这一路到底有没有语言提示。
            启动信息.ArgumentList.Add("--language")
            启动信息.ArgumentList.Add(Ai字幕语言.传参值(语言))
            ' 负数 / 脏值一律当 0（自动）：num_threads 传负数会被 ORT 当成非法值。
            启动信息.ArgumentList.Add("--threads")
            启动信息.ArgumentList.Add(Math.Max(0, 线程数).ToString(Globalization.CultureInfo.InvariantCulture))
            ' 双语空串也显式传：worker 日志里能直接看出这一路是关着还是开着。
            启动信息.ArgumentList.Add("--bilingual")
            _指定后端 = 推理档
            Volatile.Write(_推理设备, "")
            Volatile.Write(_推理忙, 0)
            _推理开始 = 0
            启动信息.ArgumentList.Add(If(Ai字幕双语.已启用(双语), Ai字幕双语.中文在上, Ai字幕双语.关闭))
            ' 发布规范：worker 与推理后端的运行数据、缓存和临时文件也只写软件目录
            ' （LOCALAPPDATA / APPDATA / TEMP / TMP / cache 均重定向到 <软件目录>\AI字幕\runtime）。
            Dim 运行根 = Ai字幕包资源.运行数据目录
            Dim 临时根 = Path.Combine(运行根, "temp")
            Try
                Directory.CreateDirectory(运行根)
                Directory.CreateDirectory(临时根)
            Catch
            End Try
            启动信息.WorkingDirectory = 程序目录
            启动信息.Environment("LOCALAPPDATA") = 运行根
            启动信息.Environment("APPDATA") = Path.Combine(运行根, "roaming")
            启动信息.Environment("TEMP") = 临时根
            启动信息.Environment("TMP") = 临时根
            启动信息.Environment("XDG_CACHE_HOME") = Path.Combine(运行根, "cache")
            启动信息.Environment("OV_CACHE_DIR") = Path.Combine(运行根, "openvino-cache")
            ' OpenVINO 的匿名遥测默认收集；worker 是隐藏窗口、无 TTY，不能指望它弹
            ' consent 对话框。仅在 consent 文件不存在时写 "0"（拒绝），已有 "1"
            ' （用户明确同意）不覆盖——这既避免静默上报，也不篡改用户选择。
            If String.Equals(配置.引擎, Ai字幕包.引擎Onnx, StringComparison.OrdinalIgnoreCase) Then
                确保OpenVINO遥测默认关闭()
            End If
            Try
                _进程 = Process.Start(启动信息)
            Catch ex As Exception
                _进程 = Nothing
                Return False
            End Try
            Try
                _进程.PriorityClass = ProcessPriorityClass.BelowNormal
            Catch
                ' 提权不足等场景不影响功能。
            End Try
            _pump线程 = New Thread(AddressOf Pump循环) With {.IsBackground = True, .Name = "AI字幕-取数"}
            Dim 代 As Integer = Interlocked.Increment(_结果线程代)
            _result线程 = New Thread(Sub() Result循环(代)) With {.IsBackground = True, .Name = "AI字幕-结果"}
            Dim 标准错误线程 = New Thread(AddressOf 排空标准错误) With {.IsBackground = True, .Name = "AI字幕-诊断"}
            _pump线程.Start()
            _result线程.Start()
            标准错误线程.Start()
            Return True
        End SyncLock
    End Function

    ''' <summary>
    ''' 停止 worker 并回收线程。关 stdin 给 worker 优雅退出机会，超时再 Kill。
    ''' 播放路径不受影响：本方法只动管道自己的线程。
    ''' </summary>
    Public Sub 停止()
        Dim 进程本地 As Process = Nothing
        SyncLock 锁
            ' 先作废这一代结果线程的收尾通知（见 _结果线程代）：本方法随后那句
            ' 同步的通知已经覆盖了"worker 停了"的语义，旧线程迟到的 Finally 不许
            ' 再把标志置回去——重启路径紧接着就是 状态机.重置()，谁后到谁害人。
            Interlocked.Increment(_结果线程代)
            _停止事件.Set()
            进程本地 = _进程
            _进程 = Nothing
        End SyncLock
        If 进程本地 Is Nothing Then Return
        Try
            If Not 进程本地.HasExited Then
                ' 关 stdin：worker 的读帧循环见到 EOF 即优雅退出。
                进程本地.StandardInput.Close()
                If Not 进程本地.WaitForExit(停止等待毫秒) Then
                    进程本地.Kill(entireProcessTree:=True)
                    ' Kill 是异步的：再等一小会儿让进程树真的退干净。重启路径紧接着
                    ' 就会拉新 worker（llama 引擎会绑固定端口），不看它离场可能撞端口。
                    进程本地.WaitForExit(1000)
                End If
            End If
        Catch ex As Exception
            Debug.WriteLine(ex)
        Finally
            进程本地.Dispose()
            状态机?.通知Worker已退出()
        End Try
    End Sub

    ' ---------------- pump 线程：内核环 → worker stdin ----------------

    Private Sub Pump循环()
        Dim 缓冲 = New Byte(初始缓冲字节 - 1) {}
        ' 异常日志限流：持续失败（例如内核没有 tap 导出）不能每轮都写一行，
        ' 否则两分钟就能把日志文件撑到几 MB。首次必记，之后每 30s 汇总一次。
        Dim 异常计数 As Integer = 0
        Dim 上次异常计时 As Long = Stopwatch.GetTimestamp()
        Try
            While Not _停止事件.IsSet
                ' 逐轮容错：切文件/停止时会话可能在"取句柄"与"读环"之间被释放
                ' （SafeHandle 抛 ObjectDisposedException）。这必须只废掉一轮——
                ' 若让异常杀死取数线程，切到下一个文件时 worker 明明在运行却
                ' 再也收不到帧，而 启动() 又会因"已在运行"直接返回 True。
                Try
                    Dim 句柄 = 句柄提供器()
                    If 句柄 Is Nothing OrElse 句柄.IsInvalid Then
                        If _停止事件.Wait(200) Then Return
                        Continue While
                    End If
                    Dim 块 As 原生音频Tap块 = Nothing
                    Dim 结果 = 读音频Tap(句柄, 缓冲, 块)
                    Select Case 结果
                        Case 原生播放器结果.成功
                            If 块.已写字节数 = 0UI AndAlso 块.采样格式 = -2 Then
                                If Not 写帧(块, 缓冲) Then Return
                                Continue While
                            End If
                            If 块.已写字节数 = 0UI Then
                                ' 空环：tap 未装（会话未开）或已排空。
                                If _停止事件.Wait(空转睡眠毫秒) Then Return
                                Continue While
                            End If
                            If Not 写帧(块, 缓冲) Then
                                Return
                            End If
                        Case 原生播放器结果.缓冲区不足
                            ' 块不消费：换大缓冲重取（块 PCM 上限由内核环容量决定）。
                            Dim 需要 = If(块.需要字节数 > 0UI, CInt(块.需要字节数), 缓冲.Length * 2)
                            If 需要 <= 缓冲.Length Then Return   ' 内核守约前提下不可达
                            缓冲 = New Byte(需要 - 1) {}
                        Case 原生播放器结果.状态无效, 原生播放器结果.参数无效, 原生播放器结果.不支持
                            ' 会话尚未就绪或 tap 未装：轻负载空转。
                            If _停止事件.Wait(空转睡眠毫秒) Then Return
                        Case Else
                            If _停止事件.Wait(5) Then Return
                    End Select
                Catch ex As ObjectDisposedException
                    If _停止事件.Wait(空转睡眠毫秒) Then Return
                Catch ex As Exception
                    异常计数 += 1
                    Dim 现在 As Long = Stopwatch.GetTimestamp()
                    If 异常计数 = 1 OrElse
                       (现在 - 上次异常计时) / CDbl(Stopwatch.Frequency) >= 30.0 Then
                        上次异常计时 = 现在
                    End If
                    If _停止事件.Wait(50) Then Return
                End Try
            End While
        Catch ex As Exception
        End Try
    End Sub

    ''' <summary>组一帧 [u32 LE metaLen][meta JSON][PCM] 写进 worker stdin。</summary>
    Private Function 写帧(块 As 原生音频Tap块, 缓冲 As Byte()) As Boolean
        Try
            Dim 元数据 = New StringBuilder(192)
            元数据.Append("{""generation"":").Append(块.代次.ToString(Globalization.CultureInfo.InvariantCulture))
            If 块.采样格式 = -2 Then 元数据.Append(",""kind"":""eof""")
            元数据.Append(",""position100ns"":").Append(块.位置100纳秒.ToString(Globalization.CultureInfo.InvariantCulture))
            元数据.Append(",""frames"":").Append(块.帧数.ToString(Globalization.CultureInfo.InvariantCulture))
            元数据.Append(",""sampleRate"":").Append(块.采样率.ToString(Globalization.CultureInfo.InvariantCulture))
            元数据.Append(",""channels"":").Append(块.声道数.ToString(Globalization.CultureInfo.InvariantCulture))
            元数据.Append(",""positions"":[")
            For i = 0 To 块.声道位置.Length - 1
                If i > 0 Then 元数据.Append(","c)
                元数据.Append(块.声道位置(i).ToString(Globalization.CultureInfo.InvariantCulture))
            Next
            元数据.Append("],""sampleFormat"":").Append(块.采样格式.ToString(Globalization.CultureInfo.InvariantCulture))
            元数据.Append(",""bytes"":").Append(块.已写字节数.ToString(Globalization.CultureInfo.InvariantCulture))
            元数据.Append("}")
            Dim 元数据字节 = Encoding.UTF8.GetBytes(元数据.ToString())
            Dim 长度前缀 = New Byte(3) {}
            Dim 元数据长度 = CInt(元数据字节.Length)
            长度前缀(0) = CByte(元数据长度 And &HFF)
            长度前缀(1) = CByte((元数据长度 >> 8) And &HFF)
            长度前缀(2) = CByte((元数据长度 >> 16) And &HFF)
            长度前缀(3) = CByte((元数据长度 >> 24) And &HFF)

            Dim 进程本地 As Process = Nothing
            SyncLock 锁
                进程本地 = _进程
            End SyncLock
            If 进程本地 Is Nothing OrElse 进程本地.HasExited Then Return False
            Dim 输入 = 进程本地.StandardInput.BaseStream
            输入.Write(长度前缀, 0, 4)
            输入.Write(元数据字节, 0, 元数据字节.Length)
            输入.Write(缓冲, 0, CInt(块.已写字节数))
            输入.Flush()
            Return True
        Catch ex As Exception
            ' worker 消失/管道断：安静退出取数线程，播放不受影响。
            Return False
        End Try
    End Function

    ' ---------------- result 线程：worker stdout → 状态机 ----------------

    Private Sub Result循环(代 As Integer)
        Try
            Dim 进程本地 As Process = Nothing
            SyncLock 锁
                进程本地 = _进程
            End SyncLock
            If 进程本地 Is Nothing Then Return
            Using 读取器 = 进程本地.StandardOutput
                While Not _停止事件.IsSet
                    Dim 行 = 读取器.ReadLine()
                    If 行 Is Nothing Then Exit While
                    If 行.Length = 0 Then Continue While
                    If Volatile.Read(_结果线程代) <> 代 Then Return
                    处理结果行(行)
                End While
            End Using
        Catch ex As Exception
        Finally
            ' 代次 gate：只有"当前这一代"结果线程的退场才算 worker 真的死了。
            ' 重启时旧线程可能在新线程已开始收结果之后才 unwinding（进程退场≠
            ' 线程退场），迟到的置位会让 状态机 把新 worker 的每条结果都当噪声
            ' 丢掉——字幕永久沉默，且没有任何一行日志提示（停止再播/改设置
            ' 重启现场，2026-10-25 实机复盘定位）。
            If Volatile.Read(_结果线程代) = 代 Then 状态机?.通知Worker已退出()
        End Try
    End Sub

    Private Sub 处理结果行(行 As String)
        Try
            Using 文档 = JsonDocument.Parse(行)
                Dim 根 = 文档.RootElement
                Dim 类型 As String = 取字符串(根, "type")
                If 类型 <> String.Empty Then
                    Select Case 类型
                        Case "inference"
                            Dim 忙 = 取布尔(根, "busy", False)
                            If 忙 Then _推理开始 = Stopwatch.GetTimestamp()
                            Volatile.Write(_推理忙, If(忙, 1, 0))
                        Case "final"
                            Dim 语言值 = 取字符串(根, "language")
                            ' matched 缺省 True：旧 worker 没这个字段，不能被当"不符"杀掉。
                            ' 只有用户显式要求"只显示所选语言"时才丢——默认那句提示压不住
                            ' 模型，但丢结果会让整片空白，那是更坏的默认。
                            Dim 匹配 = 取布尔(根, "matched", True)
                            If Not Ai字幕语言.应丢弃(语言值, 匹配, 设置.实例对象.Ai字幕语言,
                                                      Ai字幕语言.已指定(设置.实例对象.Ai字幕语言)) Then
                                Dim 译文优先 = 取布尔(根, "translationFirst", False)
                                Dim 两行 = Ai字幕双语.排列结果(取字符串(根, "text"), 取字符串(根, "text2"), 语言值, 译文优先)
                                ' 新 worker 直接为短句发布 start/end。nextPages 仅用于兼容旧包。
                                Dim 附加页 As JsonElement
                                Dim 后续页面 As List(Of (上行 As String, 下行 As String)) = Nothing
                                If 根.TryGetProperty("nextPages", 附加页) AndAlso 附加页.ValueKind = JsonValueKind.Array Then
                                    后续页面 = New List(Of (上行 As String, 下行 As String))()
                                    For Each 页 In 附加页.EnumerateArray()
                                        If 页.ValueKind <> JsonValueKind.Object Then Continue For
                                        Dim 页面 = Ai字幕双语.排列结果(取字符串(页, "text"), 取字符串(页, "text2"), 语言值, 译文优先)
                                        If Not String.IsNullOrWhiteSpace(页面.上行) Then 后续页面.Add(页面)
                                    Next
                                End If
                                Dim 条目 As New Ai字幕状态机.Ai字幕条目(
                                    取ULong(根, "generation"),
                                    取Long(根, "start100ns"),
                                    取Long(根, "end100ns"),
                                    两行.上行,
                                    语言值,
                                    两行.下行, 后续页面, _推理开始,
                                    实时音频:=Not 播放器原生接口.正在预读音频Tap(句柄提供器()),
                                    推理输入结束100纳秒:=取Long(根, "audioThrough100ns"))
                                状态机?.提交结果(条目)
                            End If
                        Case "status"
                            Dim 状态 = 取字符串(根, "state")
                            Dim 详情 = 取字符串(根, "detail")
                            ' 设备告警由宿主显示。
                            ' 让人看见：只进日志的话，用户面对的是空白字幕+无解释。
                            If 状态 = "ready" Then
                                Dim 设备 = 取字符串(根, "device")
                                If 设备 = "" Then
                                    ' 外部旧包只在描述中写实际 device。
                                    Dim 旧设备 = Text.RegularExpressions.Regex.Match(详情, "(?:^| )device=([^ ]+)")
                                    Dim 标识 = If(旧设备.Success, 旧设备.Groups(1).Value, _指定后端)
                                    Select Case 标识
                                        Case "cpu", "ov-cpu" : 设备 = "CPU"
                                        Case "npu", "ov-npu" : 设备 = "NPU"
                                        Case "gpu", "cuda", "dml", "ov-gpu", "vulkan" : 设备 = "GPU"
                                    End Select
                                End If
                                Volatile.Write(_推理设备, 设备)
                            End If
                            If 状态 = "warning" OrElse 状态 = "error" Then 记警告(详情)
                            ' 只有 worker 自述"我不干了"才当死亡。缺省按致命处理（旧 worker 没这个字段），
                            ' 但必须让"这一窗推理失败、我继续重试"（fatal=false）走开——否则本地 HTTP
                            ' 抖一次就把字幕永久关掉，而 worker 其实活得好好的。
                            If 状态 = "error" AndAlso 取布尔(根, "fatal", True) Then
                                状态机?.通知Worker已退出()
                            End If
                    End Select
                End If
            End Using
        Catch ex As Exception
            ' 单行解析失败不影响后续行。
        End Try
    End Sub

    Private Sub 排空标准错误()
        Try
            Dim 进程本地 As Process = Nothing
            SyncLock 锁
                进程本地 = _进程
            End SyncLock
            If 进程本地 Is Nothing Then Return
            Using 读取器 = 进程本地.StandardError
                While Not _停止事件.IsSet
                    If 读取器.ReadLine() Is Nothing Then Exit While
                End While
            End Using
        Catch
        End Try
    End Sub

    ' ---------------- worker warning → 用户可见 ----------------

    ''' <summary>worker 的 warning 必须让人看见，不能只躺日志文件：换了个不认
    ''' 音频端点的模型时，用户看到的是"字幕空白但没解释"，而原因 worker 早就
    ''' 说出来了。节流按文案去重：不同 warning 首见必显（启动批里设备回落与
    ''' 音频端点探测失败是两条不同的话，都得让人看见），同一条重复才 30s 收。</summary>
    Private Sub 记警告(详情 As String)
        If _提示 Is Nothing Then Return
        Dim 文本 = 警告摘要(详情)
        Dim 现在 As Long = Stopwatch.GetTimestamp()
        If 文本 = _上次警告文本 AndAlso
           (现在 - _上次警告计时) / CDbl(Stopwatch.Frequency) < 30.0 Then Return
        _上次警告文本 = 文本
        _上次警告计时 = 现在
        Try
            _提示(文本)
        Catch
            ' 提示通道失败不影响字幕本体。
        End Try
    End Sub

    ''' <summary>warning 详情是写给日志的长文，提示通道只留能读完的第一句。
    ''' WARNING 前缀是 worker 的设备回落约定，剥掉免得和 "AI 字幕：" 叠成两层
    ''' 警告样。分号串的是并列子句（"只有 X；已回落到它的默认设备；用户指定层数
    ''' 16"）——整串短就全留着；按第一个分号一刀切曾把"已回落到它的默认设备"
    ''' 这种结果说明切掉，用户只看到半句话。长了才从尾部收，收口补省略号。</summary>
    Private Shared Function 警告摘要(详情 As String) As String
        Dim 文本 = If(详情, String.Empty).Trim()
        If 文本.StartsWith("WARNING", StringComparison.Ordinal) Then
            文本 = 文本.Substring(7).TrimStart("："c, ":"c, " "c)
        End If
        If 文本 = String.Empty Then Return "AI 字幕：worker 报告异常，详见日志"
        If 文本.Length <= 50 Then Return $"AI 字幕：{文本}"
        Dim 段 = 文本.Split("；"c)
        Dim 收编 As String = 段(0)
        For i As Integer = 1 To 段.Length - 1
            If 收编.Length + 1 + 段(i).Length > 50 Then Exit For
            收编 &= "；" & 段(i)
        Next
        Return $"AI 字幕：{收编}…（详见日志）"
    End Function

    ' ---------------- JSON 取值助手（缺字段走默认，绝不抛） ----------------

    Private Shared Function 取字符串(根 As JsonElement, 名 As String) As String
        Dim 值 As JsonElement = Nothing
        If 根.TryGetProperty(名, 值) AndAlso 值.ValueKind = JsonValueKind.String Then
            Return 值.GetString()
        End If
        Return String.Empty
    End Function

    Private Shared Function 取Long(根 As JsonElement, 名 As String) As Long
        Dim 值 As JsonElement = Nothing
        If 根.TryGetProperty(名, 值) Then
            If 值.ValueKind = JsonValueKind.Number Then
                Dim n As Long
                If 值.TryGetInt64(n) Then Return n
            End If
        End If
        Return 0L
    End Function

    Private Shared Function 取ULong(根 As JsonElement, 名 As String) As ULong
        Dim 值 As JsonElement = Nothing
        If 根.TryGetProperty(名, 值) Then
            If 值.ValueKind = JsonValueKind.Number Then
                Dim n As ULong
                If 值.TryGetUInt64(n) Then Return n
            End If
        End If
        Return 0UL
    End Function

    ''' <summary>取布尔；缺字段或类型不符时返回 <paramref name="缺省"/>（向后兼容旧 worker）。</summary>
    Private Shared Function 取布尔(根 As JsonElement, 名 As String, 缺省 As Boolean) As Boolean
        Dim 值 As JsonElement = Nothing
        If 根.TryGetProperty(名, 值) Then
            Select Case 值.ValueKind
                Case JsonValueKind.True : Return True
                Case JsonValueKind.False : Return False
            End Select
        End If
        Return 缺省
    End Function


    ''' <summary>OpenVINO consent 文件不存在时写入 "0"（拒绝遥测）；已有选择不覆盖。
    ''' 失败只影响遥测偏好，不影响字幕启动。</summary>
    Private Shared Sub 确保OpenVINO遥测默认关闭()
        Try
            Dim 目录 = Path.Combine(Ai字幕包资源.运行数据目录, "Intel Corporation")
            Dim 文件 = Path.Combine(目录, "openvino_telemetry")
            If Not File.Exists(文件) Then
                Directory.CreateDirectory(目录)
                File.WriteAllText(文件, "0", Encoding.ASCII)
            End If
        Catch
        End Try
    End Sub


    Public Sub Dispose() Implements IDisposable.Dispose
        If _已释放 Then Return
        _已释放 = True
        停止()
    End Sub
End Class
