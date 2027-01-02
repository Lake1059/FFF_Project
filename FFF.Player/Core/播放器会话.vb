Imports System.Runtime.InteropServices
Imports System.Collections.Concurrent
Imports System.Drawing
Imports System.Text.Json
Imports System.Threading

Public NotInheritable Class 播放器会话
    Implements IDisposable

    Private NotInheritable Class 回调状态
        Public Property 目标 As WeakReference(Of 播放器会话)
    End Class

    Private Shared ReadOnly 共享原生回调 As 原生播放器回调 = AddressOf 接收原生事件
    Private ReadOnly 句柄 As 播放器原生句柄
    Private ReadOnly 同步上下文 As SynchronizationContext
    Private ReadOnly 释放取消源 As New CancellationTokenSource()
    Private ReadOnly 待处理事件 As New ConcurrentQueue(Of 播放器事件参数)()
    Private Const 定时文字UTF8缓存上限 As Integer = 2048
    Private Shared ReadOnly 原生播放器配置大小 As UInteger = CUInt(Marshal.SizeOf(Of 原生播放器配置)())
    Private Shared ReadOnly 原生定时文字命令大小 As UInteger = CUInt(Marshal.SizeOf(Of 原生定时文字命令)())
    Private Shared ReadOnly 原生定时文字图层大小 As UInteger = CUInt(Marshal.SizeOf(Of 原生定时文字图层)())
    Private Shared ReadOnly 原生定时文字状态大小 As UInteger = CUInt(Marshal.SizeOf(Of 原生定时文字状态)())
    Private Shared ReadOnly 原生播放器快照大小 As UInteger = CUInt(Marshal.SizeOf(Of 原生播放器快照)())
    Private Shared ReadOnly 原生视频像素探针大小 As UInteger = CUInt(Marshal.SizeOf(Of 原生视频像素探针)())
    Private Shared ReadOnly 原生音频峰值大小 As UInteger = CUInt(Marshal.SizeOf(Of 原生音频峰值)())
    ' RTX VSR 状态：内核要求 size >= sizeof(44) 且 version = PlayerApiVersion，两者缺一即拒。
    Private Shared ReadOnly 原生视频超分辨率状态大小 As UInteger =
        CUInt(Marshal.SizeOf(Of 原生视频超分辨率状态)())
    ' 自动 HDR（TrueHDR）状态：与 VSR 同尺寸同闸门（size >= sizeof(44) 且 version = 20）。
    Private Shared ReadOnly 原生视频自动HDR状态大小 As UInteger =
        CUInt(Marshal.SizeOf(Of 原生视频自动HDR状态)())
    ' 呈现节律状态：内核同样按 size >= sizeof 且 version = PlayerApiVersion 校验。
    Private Shared ReadOnly 原生呈现节律状态大小 As UInteger =
        CUInt(Marshal.SizeOf(Of 原生呈现节律状态)())
    Private ReadOnly 定时文字提交锁 As New Object()
    Private ReadOnly 定时文字UTF8缓存 As New Dictionary(Of String, IntPtr)(StringComparer.Ordinal)
    Private ReadOnly 定时文字临时指针 As New List(Of IntPtr)()
    Private ReadOnly 定时文字位图固定句柄 As New List(Of GCHandle)()
    Private 定时文字原生缓冲 As 原生定时文字命令() = Array.Empty(Of 原生定时文字命令)()
    Private 定时文字原生缓冲句柄 As GCHandle
    Private 已释放 As Integer
    Private 事件排程中 As Integer
    Private 空间音频已启用 As Integer = 1
    ' 宿主只负责 start/stop 与读状态，逐帧注入在模块泵内。

    ''' <summary>宿主对应的原生 API 版本，须与 PlayerApi.cpp 的 PlayerApiVersion 同步。</summary>
    Friend Const 期望API版本 As UInteger = 20UI

    ''' <summary>快照自己的版本，须与 PlayerSession.cpp 的 SnapshotVersion 同步。</summary>
    ''' <remarks>与 期望API版本 是两个独立的门，都是严格相等：导出面只追加所以 API 轴很少动，
    ''' 快照结构追加字段时版本独立递增。当前宿主请求完整布局，创建时校验此版本。</remarks>
    Friend Const 原生播放器快照版本 As UInteger = 26UI

    Public Sub New(配置 As 播放器配置)
        ArgumentNullException.ThrowIfNull(配置)
        配置.验证()
        空间音频已启用 = If(配置.启用空间音频 AndAlso Not 配置.启用单声道音频, 1, 0)
        ' 创建前检查实际加载的内核版本；配置大小仍由 FFF3FP_Create 校验。
        Dim 内核API版本 = 播放器原生接口.FFF3FP_GetApiVersion()
        If 内核API版本 <> 期望API版本 Then
            Throw New InvalidOperationException(
                $"FFF.Native 的 3FP API 版本不匹配：内核为 {内核API版本}，本程序需要 {期望API版本}。" &
                "请确认 FFF.Native.dll 与播放器来自同一次发布（两者必须一起替换）。")
        End If
        同步上下文 = 配置.事件同步上下文
        Dim 状态 = New 回调状态()
        Dim 回调句柄 = GCHandle.Alloc(状态)
        Dim 端点指针 = IntPtr.Zero
        Try
            If Not String.IsNullOrEmpty(配置.音频端点标识) Then 端点指针 = Marshal.StringToCoTaskMemUTF8(配置.音频端点标识)
            ' -1 按窗口所在显示器选卡；0 是合法适配器索引。
            ' 自适应CPU预缩放（上传前降档）内核默认是关的，本次所有性能读数都在关闭态下取
            ' —— 快照里 降档重采样时长 恒为 0、bytes_per_upload 恒等于整帧字节数就是证据。
            ' 这条最省字节的通路此前从未被量过；下面那个环境变量只是给测量开门，不设时逐字
            ' 保持现网行为。（注：多行对象初始值设定项里不能夹注释行，说明写在这里。）
            ' 门控打开时阈值一并从现网 20% 压到 1%：本机当前最好的 8K HEVC 臂只丢约 4%，
            ' 用 20% 永远越不过门槛，那一臂就退化成"开了但没启用"，量不到降档的代价与收益。
            ' 解码线程阶梯（自适应解码线程）取 1：内核 PlacementPolicy 的三档放只在非 0 时参与，
            ' 留 0 会把 9b82322（PR #27）那条已合并的通路整个关成死代码。
            Dim 原生配置 As New 原生播放器配置 With {
                .大小 = 原生播放器配置大小, .版本 = 期望API版本,
                .输出窗口 = 配置.输出窗口句柄, .解码器 = CUInt(配置.解码器),
                .色彩模式 = CUInt(配置.色彩模式), .SDR峰值 = 配置.SDR峰值尼特,
                .HDR峰值 = 配置.HDR峰值尼特, .SDR纸白 = 配置.SDR纸白尼特,
                .音频端点UTF8 = 端点指针,
                .回调 = Marshal.GetFunctionPointerForDelegate(共享原生回调),
                .回调上下文 = GCHandle.ToIntPtr(回调句柄),
                .视频缩放质量 = CUInt(配置.缩放质量),
                .强制HDR输出 = If(配置.强制HDR输出, 1UI, 0UI),
                .首选适配器索引 = -1,
                .SDRscRGB模式 = 配置.SDRscRGB模式,
                .自适应CPU预缩放 = If(Environment.GetEnvironmentVariable("FFF3FP_ADAPTIVE_DOWNSCALE") = "1", 1UI, 0UI),
                .自适应CPU预缩放丢帧百分比 = If(Environment.GetEnvironmentVariable("FFF3FP_ADAPTIVE_DOWNSCALE") = "1", 1UI, 20UI),
                .自适应解码线程 = 1UI,
                .软解最小线程数 = 4UI,
                .软解最大线程数 = 32UI,
                .解码升档丢帧百分比 = 10UI,
                .解码降档丢帧百分比 = 2UI
            }
            Dim 原生指针 = IntPtr.Zero
            Dim 结果 = 播放器原生接口.FFF3FP_Create(原生配置, 原生指针)
            If 结果 <> 原生播放器结果.成功 Then Throw New 播放器异常(CInt(结果), "创建 3FP 播放器会话失败。")
            句柄 = New 播放器原生句柄(原生指针, 回调句柄)
            状态.目标 = New WeakReference(Of 播放器会话)(Me)
        Catch
            If 回调句柄.IsAllocated Then 回调句柄.Free()
            Throw
        Finally
            If 端点指针 <> IntPtr.Zero Then Marshal.FreeCoTaskMem(端点指针)
        End Try
        Try
            检查结果(播放器原生接口.FFF3FP_ConfigurePlaybackPerformance(句柄,
                配置.首选解码适配器索引, CUInt(配置.视频缓冲区策略), CUInt(配置.音频缓冲区策略)))
            检查结果(播放器原生接口.FFF3FP_SetMonoAudio(句柄, If(配置.启用单声道音频, 1UI, 0UI)))
            ' 渲染后端始终显式下发：原生默认已是 D3D12，D3D11 用户同样需要显式选择。
            If 播放器原生接口.支持渲染后端 Then
                检查结果(播放器原生接口.设置渲染后端(句柄, 配置.渲染引擎))
            End If
        Catch
            释放()
            Throw
        End Try
        ' 快照轴是第二个版本门，Create 不查它：混版（旧 FFF.Native.dll + 新播放器）时
        ' 每次快照读取都吃 InvalidArgument，界面上只是信息图层一路空白、时长与解码器全空，
        ' 没有任何一处会报错。这里在会话建好后立刻打一枪，把混版压在启动期。
        Try
            Dim 试探 As New 原生播放器快照 With {
                .大小 = 原生播放器快照大小, .版本 = 原生播放器快照版本}
            If 播放器原生接口.FFF3FP_GetSnapshot(句柄, 试探) <> 原生播放器结果.成功 Then
                Throw New InvalidOperationException(
                    $"FFF.Native 的快照版本不匹配：内核拒绝了声明 v{原生播放器快照版本} 的快照请求。" &
                    "请确认 FFF.Native.dll 与播放器来自同一次发布（两者必须一起替换）。")
            End If
        Catch
            释放()
            Throw
        End Try
    End Sub

    Public Event 播放器事件 As EventHandler(Of 播放器事件参数)
    Public Event 状态变化 As EventHandler(Of 播放器事件参数)
    Public Event 打开完成 As EventHandler(Of 播放器事件参数)
    Public Event 操作完成 As EventHandler(Of 播放器事件参数)
    Public Event 播放结束 As EventHandler(Of 播放器事件参数)
    Public Event 错误 As EventHandler(Of 播放器事件参数)
    Public Event 色彩模式变化 As EventHandler(Of 播放器事件参数)
    Public Event 设备变化 As EventHandler(Of 播放器事件参数)
    ''' <summary>首帧真正上屏（FFF3FPEvent::FirstFramePresented=8）。强类型载荷已解析好
    ''' presented/total/width/height；通用 <see cref="播放器事件"/> 仍会带原始 detail JSON。</summary>
    Public Event 首帧呈现 As EventHandler(Of 首帧呈现事件参数)

    Public Sub 打开(本地路径 As String)
        ArgumentException.ThrowIfNullOrWhiteSpace(本地路径)
        SyncLock 色彩模块锁
            ' 先清掉旧片的处理器游标和变换表。视频处理器在 OpenCompleted 后才接触新一代边数据环。
            Dim 原结果就绪 = Volatile.Read(色彩变换结果就绪)
            Dim 已停泵 = 停止色彩变换处理器()
            准备外部模块()
            Try
                调用打开路径(本地路径)
            Catch
                If 已停泵 Then
                    启动色彩变换处理器()
                    Volatile.Write(色彩变换结果就绪, 原结果就绪)
                End If
                Throw
            End Try
            ' 双流素材的辅助层请求必须在播放器第一次推进 demuxer 之前挂上。
            ' OpenCompleted 是事件循环里才派发的，等它会把首段 EL 包跑过去；
            ' 这里在 Open 返回后立即启动同一套模块注入泵。
            ' 注意这条“早期泵”仍在旧媒体的流侧数据/帧环尚未拆除时启动（原生 Open
            ' 只是入队），它读到的可能是上一部片的 DOVI 配置/帧元数据；因此结果就绪
            ' 保持为 0，等 OpenCompleted 新流绑定后再重起泵、丢弃旧状态。
            启动色彩变换处理器(允许打开中:=True)
            ' VRR 低时延偏好只在自适应降速时生效，旧内核忽略。
            播放器原生接口.设置呈现配置(取得句柄(), True)
        End SyncLock
    End Sub

    ' 音频表需在打开音轨前安装，视频处理器需等边数据环切到新媒体。调用方持有色彩模块锁。
    Private Sub 准备外部模块()
        If Volatile.Read(已释放) <> 0 Then Return
        Try
            If 色彩模块实例 Is Nothing Then
                Dim 原因 As String = Nothing
                Dim 模块 = 外部模块接口.尝试装载(原因)
                If 模块 Is Nothing Then Return
                Dim 授权 = 模块.授权状态()
                If 授权 = 外部授权状态.已锁定 OrElse
                    (授权 <> 外部授权状态.就绪 AndAlso Not 模块.处理器可用) Then
                    模块.Dispose()
                    Return
                End If
                色彩模块实例 = 模块
            End If
        Catch
            Return
        End Try

        Try
            安装音频渲染插槽()
        Catch
            ' 保持内核自带的音频渲染。
        End Try
        Try
            安装音频直通插槽()
        Catch
            ' 保持解码输出。
        End Try
    End Sub

    Private Function 启动色彩变换处理器(Optional 允许打开中 As Boolean = False) As Boolean
        If Volatile.Read(已释放) <> 0 OrElse 色彩模块实例 Is Nothing Then Return False
        Try
            If Not 色彩模块实例.处理器可用 OrElse Not 播放器原生接口.支持帧边数据环 OrElse
                Not 播放器原生接口.支持动态元数据注入 Then Return False
            If Not 允许打开中 Then
                Select Case 当前快照.状态
                    Case 播放状态.就绪, 播放状态.正在播放, 播放状态.已暂停, 播放状态.播放结束
                    Case Else
                        Return False
                End Select
            End If
            Return 色彩模块实例.启动处理器(句柄.DangerousGetHandle())
        Catch
            Return False
        End Try
    End Function

    Private Function 停止色彩变换处理器() As Boolean
        ' 任何停止（换片、停止播放、关闭媒体）都立即撤销旧结果的可读性。
        Volatile.Write(色彩变换结果就绪, 0)
        If 色彩模块实例 Is Nothing OrElse Not 色彩模块实例.处理器可用 Then Return False
        Dim 已停泵 = 色彩模块实例.停止处理器(句柄.DangerousGetHandle())
        ' 处理器交给别的会话后，旧会话的渲染器仍可能持有上一条变换表。
        播放器原生接口.清除外部色彩变换(句柄)
        Return 已停泵
    End Function

    ''' <summary>
    ''' OpenCompleted：新流已经绑定、旧帧环/流侧数据已清空。此时重起注入泵
    ''' （Start 会清零模块状态），丢弃打开期间早期泵在旧媒体上可能读到的
    ''' DOVI 配置/P5 标签/峰值。否则新片没有 DOVI 帧时，旧标签会一直留在模块状态里。
    ''' 调用方持有色彩模块锁。
    ''' </summary>
    Private Sub 媒体绑定后重启色彩变换处理器()
        停止色彩变换处理器()
        Dim 已启动 = 启动色彩变换处理器()
        If 已启动 OrElse 色彩模块实例 Is Nothing OrElse Not 色彩模块实例.处理器可用 Then
            Volatile.Write(色彩变换结果就绪, 1)
        End If
    End Sub

    ''' <summary>解锁后装载模块并启动注入泵。没有可用处理器时返回 False。</summary>
    Public Function 唤醒色彩变换通路() As Boolean
        SyncLock 色彩模块锁
            If Volatile.Read(已释放) <> 0 Then Return False
            准备外部模块()
            Dim 已启动 = 启动色彩变换处理器()
            If 已启动 Then Volatile.Write(色彩变换结果就绪, 1)
            Return 已启动
        End SyncLock
    End Function

    ''' <summary>
    ''' 宿主打开媒体的有界等待时间。默认 10 秒，可用 FFF_OPEN_TIMEOUT_SECONDS
    ''' 在 1..120 秒范围内覆盖，便于大文件/慢盘排障。
    ''' </summary>
    Private Shared Function 读取打开超时秒() As Double
        Dim 文本 = Environment.GetEnvironmentVariable("FFF_OPEN_TIMEOUT_SECONDS")
        Dim 值 As Double
        If Double.TryParse(文本, Globalization.NumberStyles.Float,
                           Globalization.CultureInfo.InvariantCulture, 值) AndAlso
            值 >= 1 AndAlso 值 <= 120 Then
            Return 值
        End If
        Return 10.0
    End Function

    Public Function 打开Async(本地路径 As String, Optional 取消标记 As CancellationToken = Nothing) As Task
        If 取消标记.IsCancellationRequested Then Return Task.FromCanceled(取消标记)
        Dim 完成源 As New TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously)
        Dim 联合取消 = CancellationTokenSource.CreateLinkedTokenSource(取消标记, 释放取消源.Token)
        Dim 超时秒 = 读取打开超时秒()
        Dim 超时源 As New CancellationTokenSource()
        Dim 取消注册 As CancellationTokenRegistration
        Dim 超时注册 As CancellationTokenRegistration
        Dim 已结束 As Integer
        Dim 完成处理 As EventHandler(Of 播放器事件参数) = Nothing
        Dim 错误处理 As EventHandler(Of 播放器事件参数) = Nothing
        Dim 清理 As Action = Sub()
                               RemoveHandler 打开完成, 完成处理
                               RemoveHandler 错误, 错误处理
                               取消注册.Unregister()
                               超时注册.Unregister()
                               超时源.Dispose()
                               联合取消.Dispose()
                           End Sub
        完成处理 = Sub(sender, e)
                   If Interlocked.Exchange(已结束, 1) <> 0 Then Return
                   完成源.TrySetResult()
                   清理()
               End Sub
        错误处理 = Sub(sender, e)
                   If Interlocked.Exchange(已结束, 1) <> 0 Then Return
                   完成源.TrySetException(New 播放器异常(-1, 读取事件消息(e.详情JSON)))
                   清理()
               End Sub
        AddHandler 打开完成, 完成处理
        AddHandler 错误, 错误处理
        取消注册 = 联合取消.Token.Register(
            Sub()
                If Interlocked.Exchange(已结束, 1) <> 0 Then Return
                完成源.TrySetCanceled(If(取消标记.IsCancellationRequested, 取消标记, 联合取消.Token))
                If Volatile.Read(已释放) = 0 Then
                    Try
                        播放器原生接口.FFF3FP_Close(取得句柄())
                    Catch
                    End Try
                End If
                清理()
            End Sub)
        ' Cancellation can win synchronously during the registration above and
        ' dispose the timeout source before we get here.
        If Volatile.Read(已结束) <> 0 Then Return 完成源.Task
        Try
            超时注册 = 超时源.Token.Register(
                Sub()
                    If Interlocked.Exchange(已结束, 1) <> 0 Then Return
                    完成源.TrySetException(New TimeoutException(
                        $"打开媒体超时（{超时秒:0.#} 秒）：{本地路径}"))
                    If Volatile.Read(已释放) = 0 Then
                        Try
                            播放器原生接口.FFF3FP_Close(取得句柄())
                        Catch
                        End Try
                    End If
                    清理()
                End Sub)
            超时源.CancelAfter(TimeSpan.FromSeconds(超时秒))
        Catch ex As ObjectDisposedException
            ' The cancellation path already completed and cleaned up; return the
            ' canceled/faulted task rather than throwing from a race loser.
            Return 完成源.Task
        End Try
        ' Register may invoke the callback synchronously when cancellation races
        ' with registration. Do not enqueue an open after the task has completed.
        If Volatile.Read(已结束) <> 0 Then Return 完成源.Task
        Try
            打开(本地路径)
        Catch
            If Interlocked.Exchange(已结束, 1) = 0 Then 清理()
            Throw
        End Try
        Return 完成源.Task
    End Function

    Public Sub 播放()
        检查结果(播放器原生接口.FFF3FP_Play(取得句柄()))
    End Sub
    Public Sub 暂停()
        检查结果(播放器原生接口.FFF3FP_Pause(取得句柄()))
    End Sub
    Public Sub 丢弃音频输出()
        检查结果(播放器原生接口.FFF3FP_DiscardAudioOutput(取得句柄()))
    End Sub
    Public Sub 停止()
        SyncLock 色彩模块锁
            检查结果(播放器原生接口.FFF3FP_Stop(取得句柄()))
            停止色彩变换处理器()
        End SyncLock
    End Sub
    Public Sub 关闭媒体()
        SyncLock 色彩模块锁
            检查结果(播放器原生接口.FFF3FP_Close(取得句柄()))
            停止色彩变换处理器()
        End SyncLock
    End Sub
    Public Sub 跳转(位置 As TimeSpan)
        If 位置 < TimeSpan.Zero Then Throw New ArgumentOutOfRangeException(NameOf(位置))
        检查结果(播放器原生接口.FFF3FP_Seek(取得句柄(), 位置.Ticks))
    End Sub
    Public Sub 跳转到关键帧(位置 As TimeSpan)
        If 位置 < TimeSpan.Zero Then Throw New ArgumentOutOfRangeException(NameOf(位置))
        检查结果(播放器原生接口.FFF3FP_SeekKeyframe(取得句柄(), 位置.Ticks))
    End Sub
    Public Sub 跳转到帧(帧序号 As Long)
        If 帧序号 < 0 Then Throw New ArgumentOutOfRangeException(NameOf(帧序号))
        检查结果(播放器原生接口.FFF3FP_SeekFrame(取得句柄(), 帧序号))
    End Sub
    Public Sub 上一帧()
        检查结果(播放器原生接口.FFF3FP_StepFrame(取得句柄(), -1))
    End Sub
    Public Sub 下一帧()
        检查结果(播放器原生接口.FFF3FP_StepFrame(取得句柄(), 1))
    End Sub
    Public Sub 上一关键帧()
        检查结果(播放器原生接口.FFF3FP_StepKeyframe(取得句柄(), -1))
    End Sub
    Public Sub 下一关键帧()
        检查结果(播放器原生接口.FFF3FP_StepKeyframe(取得句柄(), 1))
    End Sub
    Public Sub 选择视频流(索引 As Integer)
        ' 轨道切换同样会重建帧环/流侧数据。先停泵并撤销旧结果，等 select-video
        ' 操作完成（新轨道已绑定）后由事件重启泵，否则旧轨道的 P5 标签会挂到
        ' 无 DOVI 元数据的新轨道上。
        SyncLock 色彩模块锁
            Dim 原结果就绪 = Volatile.Read(色彩变换结果就绪)
            Dim 已停泵 = 停止色彩变换处理器()
            Try
                检查结果(播放器原生接口.FFF3FP_SelectVideoStream(取得句柄(), 索引))
            Catch
                If 已停泵 Then
                    启动色彩变换处理器()
                    Volatile.Write(色彩变换结果就绪, 原结果就绪)
                End If
                Throw
            End Try
        End SyncLock
    End Sub
    Public Sub 选择音频流(索引 As Integer)
        检查结果(播放器原生接口.FFF3FP_SelectAudioStream(取得句柄(), 索引))
    End Sub
    Public Sub 加载外部音轨(本地路径 As String, Optional 流索引 As Integer = -1, Optional 偏移 As TimeSpan = Nothing)
        调用路径(Function(h, p) 播放器原生接口.FFF3FP_LoadExternalAudio(h, p, 流索引, 偏移.Ticks), 本地路径)
    End Sub
    Public Sub 清除外部音轨()
        检查结果(播放器原生接口.FFF3FP_ClearExternalAudio(取得句柄()))
    End Sub
    Public Sub 设置外部音轨偏移(偏移 As TimeSpan)
        检查结果(播放器原生接口.FFF3FP_SetExternalAudioOffset(取得句柄(), 偏移.Ticks))
    End Sub
    ''' <summary>内嵌音轨的音频延迟（唇音同步）：正值 = 声音落后于画面。
    ''' 外挂音轨请用 加载外部音轨/设置外部音轨偏移。内核约束 ±10 分钟；
    ''' 会话级偏好：跨 关闭/打开媒体 保留。内核收到后会重 seek 使其立即生效。</summary>
    Public Sub 设置音频延迟(延迟 As TimeSpan)
        检查结果(播放器原生接口.FFF3FP_SetAudioDelay(取得句柄(), 延迟.Ticks))
    End Sub
    Public Sub 设置色彩模式(模式 As 色彩输出模式, SDR峰值尼特 As Single, HDR峰值尼特 As Single,
                         SDR纸白尼特 As Single, Optional 强制HDR输出 As Boolean = False)
        检查结果(播放器原生接口.FFF3FP_SetColorMode(取得句柄(), CUInt(模式), SDR峰值尼特,
                                                  HDR峰值尼特, SDR纸白尼特,
                                                  If(强制HDR输出, 1UI, 0UI)))
    End Sub
    ''' <summary>读回呈现器实际在按什么配速：面板声明值/网格标定值/生效上限/是否锁上/
    ''' 没锁的原因/提交精度，以及屏幕停留格数的带内对账。诊断用，不改变任何行为。
    ''' 窗口翻帧上限本身不可调：内核恒取 min(面板率, 视频率)。</summary>
    Friend Function 读取呈现节律状态() As 原生呈现节律状态
        Dim 值 As New 原生呈现节律状态 With {.大小 = 原生呈现节律状态大小, .版本 = 期望API版本}
        检查结果(播放器原生接口.FFF3FP_GetPresentPacingStatus(取得句柄(), 值))
        Return 值
    End Function
    Public Sub 设置输出窗口(窗口句柄 As IntPtr)
        检查结果(播放器原生接口.FFF3FP_SetOutputWindow(取得句柄(), 窗口句柄))
    End Sub
    Public Sub 设置窗口移动状态(启用 As Boolean)
        检查结果(播放器原生接口.FFF3FP_SetInteractiveMove(取得句柄(), If(启用, 1UI, 0UI)))
    End Sub
    Public Sub 设置360视角(启用 As Boolean, 水平角度 As Single, 垂直角度 As Single,
                       Optional 视场角 As Single = 90.0F)
        If Not Single.IsFinite(水平角度) OrElse Not Single.IsFinite(垂直角度) OrElse
            Not Single.IsFinite(视场角) OrElse 视场角 <= 0 Then
            Throw New ArgumentOutOfRangeException(NameOf(视场角))
        End If
        检查结果(播放器原生接口.FFF3FP_Set360View(取得句柄(), If(启用, 1UI, 0UI),
                                                水平角度, 垂直角度, 视场角))
    End Sub

    ''' <summary>视图旋转（四分一转，顺时针 0..3）。内核不支持时静默忽略（旧内核回落）。</summary>
    Public Sub 设置视图旋转(四分一转 As UInteger)
        If 四分一转 > 3UI Then Throw New ArgumentOutOfRangeException(NameOf(四分一转))
        播放器原生接口.设置视图旋转(取得句柄(), 四分一转)
    End Sub

    ''' <summary>当前视图旋转（四分一转，顺时针）。内核不支持旋转时恒为 0。</summary>
    Public ReadOnly Property 本机旋转 As UInteger
        Get
            ' 内核会在打开媒体时自动转正，必须读取实际方向，不能仅缓存手动设置值。
            Dim 当前 As UInteger
            If 播放器原生接口.读取视图旋转(取得句柄(), 当前) Then Return 当前
            Return 0UI
        End Get
    End Property

    ''' <summary>本机加载的内核是否提供显式 VRR 策略入口（旧内核返回 False）。</summary>
    Public ReadOnly Property 支持VRR配置 As Boolean
        Get
            Return 播放器原生接口.支持VRR配置
        End Get
    End Property

    ''' <summary>显式 VRR 开关：True = 请求 tearing 低时延路径。
    ''' <para>内核不支持该导出或返回非成功时静默忽略，不把一次开关变成错误弹窗（同
    ''' 设置视频超分辨率）。限制：不探测面板是否真为 VRR，固定刷新率面板误开会撕裂，
    ''' DXGI 无可靠显示侧查询。</para></summary>
    Public Sub 设置VRR(启用 As Boolean)
        播放器原生接口.设置VRR配置(取得句柄(), 启用)
    End Sub

    ''' <summary>本机加载的内核是否提供 RTX 视频超分辨率入口。
    ''' 供 UI 决定"置灰 + 说明"还是"可切换"，不是靠试调用捕获异常来猜。</summary>
    Public ReadOnly Property 支持视频超分辨率 As Boolean
        Get
            Return 播放器原生接口.支持视频超分辨率
        End Get
    End Property

    ''' <summary>RTX 视频超分辨率开关：True = 请求 Auto（内核逐帧判定要不要真用），
    ''' False = 请求 Off。
    ''' <para>内核不支持该导出、或返回非成功时**静默忽略**：VSR 是可选增强，
    ''' 不该让一次开关把播放会话变成错误弹窗。UI 侧用 支持视频超分辨率 区分
    ''' "没这个能力"与"有但这一帧没满足条件"。</para>
    ''' <para>注意：重新请求 True 会清掉内核的"驱动拒绝"闩并重新探测，
    ''' 所以关掉再打开就是那条唯一的复位路径。</para></summary>
    Public Sub 设置视频超分辨率(开启 As Boolean)
        If Not 播放器原生接口.设置视频超分辨率(取得句柄(), 开启) Then Return
        本机视频超分辨率已请求 = 开启
    End Sub

    ''' <summary>宿主侧最后一次成功登记的请求（仅供 UI 回显勾选态；
    ''' 真实生效与否要看 读取视频超分辨率状态）。</summary>
    Public Property 本机视频超分辨率已请求 As Boolean = False

    ''' <summary>读取内核的 VSR 状态。内核不支持或未成功时返回 False。
    ''' Friend 而非 Public：状态是 Friend 结构，Public 成员不能外泄它（BC30909）。</summary>
    Friend Function 读取视频超分辨率状态(ByRef 状态 As 原生视频超分辨率状态) As Boolean
        状态 = New 原生视频超分辨率状态 With {
            .大小 = 原生视频超分辨率状态大小, .版本 = 期望API版本}
        Return 播放器原生接口.读取视频超分辨率状态(取得句柄(), 状态)
    End Function

    ''' <summary>本机加载的内核是否提供自动 HDR（TrueHDR）入口。
    ''' 供 UI 决定"置灰 + 说明"还是"可切换"，与 VSR 同一分工。</summary>
    Public ReadOnly Property 支持视频自动HDR As Boolean
        Get
            Return 播放器原生接口.支持视频自动HDR
        End Get
    End Property

    ''' <summary>自动 HDR 开关：True = 请求 Auto（内核逐帧判定要不要真用），False = 请求 Off。
    ''' <para>内核不支持该导出、或返回非成功时**静默忽略**：与 VSR 同性质的可选增强，
    ''' 不该让一次开关把播放会话变成错误弹窗。</para>
    ''' <para>注意两点与 VSR 不同：① compare 模式激活时内核返回 InvalidState——
    ''' 互斥是内核强制的（对比模式不许任何帧增强），宿主不绕过；② 重新请求 True 同样会清掉
    ''' 内核的"驱动拒绝"闩并重新探测，所以关掉再打开就是那条唯一的复位路径。</para></summary>
    Public Sub 设置视频自动HDR(开启 As Boolean)
        If Not 播放器原生接口.设置视频自动HDR(取得句柄(), 开启) Then Return
        本机视频自动HDR已请求 = 开启
    End Sub

    ''' <summary>宿主侧最后一次成功登记的请求（仅供 UI 回显勾选态；
    ''' 真实生效与否要看 读取视频自动HDR状态）。</summary>
    Public Property 本机视频自动HDR已请求 As Boolean = False

    ''' <summary>读取内核的自动 HDR 状态。内核不支持或未成功时返回 False。</summary>
    Friend Function 读取视频自动HDR状态(ByRef 状态 As 原生视频自动HDR状态) As Boolean
        状态 = New 原生视频自动HDR状态 With {
            .大小 = 原生视频自动HDR状态大小, .版本 = 期望API版本}
        Return 播放器原生接口.读取视频自动HDR状态(取得句柄(), 状态)
    End Function

    ''' <summary>本机加载的内核是否导出了 GainMap 切换入口（旧内核返回 False）。</summary>
    Public ReadOnly Property 支持GainMap切换 As Boolean
        Get
            Return 播放器原生接口.支持GainMap切换
        End Get
    End Property

    ''' <summary>静态图片：在 GainMap（已施加缓冲）与原始底图之间切换。
    ''' <para>无符号 / 句柄无效 / 内核返回非成功（非静图、无可用底图等）一律返回 False，不抛——
    ''' 与自动 HDR 同性质的可选增强，失败由 UI 恢复开关态并提示，不把会话变成错误弹窗。</para></summary>
    Public Function 设置GainMap启用(启用 As Boolean) As Boolean
        Dim 目标 = 取得句柄()
        If 目标 Is Nothing OrElse 目标.IsInvalid Then Return False
        Return 播放器原生接口.设置GainMap启用(目标, 启用)
    End Function

    ''' <summary>内核当前实际解码所在的 DXGI 适配器索引（-1 = 软件解码、没有视频，
    ''' 或这台内核未导出该查询）。
    ''' <para>与 <see cref="播放性能选项.GPU设备索引"/> 的分工：那个是用户**请求**的卡，
    ''' 这个是打开路径真正落到的卡。自动选卡（首选索引 -1）以及主卡硬解失败后回退到
    ''' 另一张适配器时，两者会不同 —— 信息层要显示的是后者。</para>
    ''' <para>软解时内核回 hardware = 0，这里一律归一成 -1，调用方只看索引就能决定
    ''' 显示"GPU + 卡名"还是"CPU"。</para></summary>
    Friend Function 实际解码适配器索引() As Integer
        If Volatile.Read(已释放) <> 0 Then Return -1
        Dim 目标 = 句柄
        If 目标 Is Nothing OrElse 目标.IsInvalid Then Return -1
        Dim 信息 = 播放器原生接口.读取解码适配器(目标)
        If 信息 Is Nothing OrElse 信息.Value.硬件解码 = 0UI Then Return -1
        Return 信息.Value.适配器索引
    End Function

    ''' <summary>把内核的原因码翻成人话。逐值对应 FFF3FPVideoSuperResolutionReason。    ''' <para>最后一句是刻意的：内核的"生效"只表示驱动没有拒绝这次请求，
    ''' 该路径没有任何能力查询可用（实测连伪造的 GUID 都返回成功），
    ''' 所以这里不能写成"已增强"。</para></summary>
    Friend Shared Function 视频超分辨率状态文本(状态 As 原生视频超分辨率状态) As String
        If 状态.生效 <> 0UI Then
            Dim 文本 = "驱动已接受本次请求（不等于画面已被增强）"
            If 状态.原因 = 10UI Then
                文本 &= "；当前帧率明显低于片源，建议关闭超分以保住帧率"
            End If
            Return 文本
        End If
        Select Case 状态.原因
            ' 内核的 原因 初值就是 NotRequested，不等于用户没勾：请求已下发但本帧还没走到
            ' 超分那条路（自动 HDR 占用处理通道、compare 模式互斥）时它仍是这个值。
            Case 1UI : Return If(状态.请求模式 = 0UI, "未请求",
                               "已请求，内核正在初始化/尚未完成本帧判定")
            Case 2UI : Return "渲染适配器不是 NVIDIA"
            Case 3UI : Return "当前不是放大（窗口不大于画面）；把播放窗口拉大或全屏才会生效"
            Case 4UI : Return $"源高度 {状态.源高} 不在 360..1440 区间（4K/8K 源本功能不适用）"
            Case 5UI : Return "源格式/画面模式不支持送入视频处理器（需 4:2:0 NV12/P010、位深≤10、非隔行、非全景/封面）"
            Case 6UI : Return "驱动拒绝、桥接初始化失败或已闩住；关掉再打开可重新探测"
            ' 内核明确报了这一值（FFF.Player.Api.h:753 YieldedToAutoHdr），漏了它就会落到
            ' Case Else 报"内核未报告原因"——把一条有名字的读数说成没有。
            Case 7UI : Return "自动 HDR 占用同一条视频处理器通道，本次超分未单独生效（两者互斥）"
            Case 8UI : Return "视频处理通道未接入（DX11 与 DX12 均有各自的 RTX 超分实现）"
            Case 9UI : Return "高帧率下超分跟不上片源，已自动关闭超分以保住满帧"
            Case 10UI : Return "当前帧率明显低于片源，建议关闭超分以保住帧率"
            Case Else : Return If(状态.驱动拒绝闩 <> 0UI, "驱动拒绝过", "内核未报告原因")
        End Select
    End Function

    ''' <summary>Tab 图层的超分行：一个判词 + 一句人话，仅此两样。判词固定两态开头
    ''' （已激活 / 未生效），未请求时不显示，判据仍然取自内核的 生效 字段
    ''' 而不是用户的勾选态——勾选态实测不等于生效，拿它点亮就是假凭证。
    ''' 裸读数（active / reason / 尺寸 / 闩）不进界面：人话与字段并排会把行挤到窗口右沿
    ''' 截断，而排查要的原值 FFF3FP_GetVideoSuperResolutionStatus 逐字段都还在报。</summary>
    Friend Shared Function 视频超分辨率图层文本(状态 As 原生视频超分辨率状态) As String
        If 状态.请求模式 = 0UI Then Return Nothing
        If 状态.生效 <> 0UI Then
            Dim 文本 = "已激活 · 驱动已接受（不等于画面已被增强）"
            If 状态.原因 = 10UI Then 文本 &= " · 帧率不足，建议关闭"
            Return 文本
        End If
        Return "未生效 · " & 视频超分辨率状态文本(状态)
    End Function

    ''' <summary>把内核的原因码翻成人话。逐值对应 FFF3FPVideoAutoHdrReason。
    ''' <para>与 VSR 的本质差别写进文案：TrueHDR 有真实的能力探测
    ''' （VideoProcessorGetStreamExtension 读回 1），所以 "生效" 比 VSR 的"驱动没拒绝"
    ''' 更强——但它仍然不是画质保证：生成的 HDR 是驱动算的，强度档位归 NVIDIA App，
    ''' 本程序设不了也读不回来。文案说"已启用"不说"已增强"。</para></summary>
    Friend Shared Function 视频自动HDR状态文本(状态 As 原生视频自动HDR状态) As String
        If 状态.生效 <> 0UI Then
            Dim 文本 = $"自动 HDR 已启用（驱动探测器通过，最后一帧 Blt 成功；" &
                       $"源 {状态.源宽}×{状态.源高} → PQ/BT.2020 {状态.输出宽}×{状态.输出高}）"
            If 状态.原因 = 10UI Then
                文本 &= "；当前帧率明显低于片源，建议关闭自动 HDR 以保住帧率"
            End If
            Return 文本
        End If
        Select Case 状态.原因
            ' 与超分同理：NotRequested 是内核初值，请求已下发但本帧还没走到这条通道时
            ' 它仍是这个值，不能翻成"未请求"。
            Case 1UI : Return If(状态.请求模式 = 0UI, "未请求", "已请求，内核正在初始化/尚未完成本帧判定")
            Case 2UI : Return "渲染适配器不是 NVIDIA"
            Case 3UI : Return "驱动不支持该私有流扩展（探测未读到 1）"
            Case 4UI : Return "当前源不是 SDR（HDR 源不予转换）"
            Case 5UI : Return "当前输出路径不是 HDR（需 10 位 HDR 输出契约）"
            Case 6UI : Return "源格式/画面模式不支持送入视频处理器（需 4:2:0、非隔行等）"
            Case 7UI : Return "驱动拒绝、Blt 失败或桥接初始化失败，已闩住；关掉再打开可重新探测"
            Case 8UI : Return "视频处理通道未接入（DX11 与 DX12 均有各自的自动 HDR 实现）"
            Case 9UI : Return "高帧率下 TrueHDR 跟不上，已自动回退到 SDR 渲染"
            Case 10UI : Return "当前帧率明显低于片源，建议关闭自动 HDR 以保住帧率"
            Case Else : Return If(状态.驱动拒绝闩 <> 0UI, "驱动拒绝过", "内核未报告原因")
        End Select
    End Function

    ''' <summary>Tab 图层的自动 HDR 行，与超分行同一条规则：判词 + 一句人话，不摊字段。
    ''' 判词取自内核的 生效 而不是勾选态——自动 HDR 与 compare 模式互斥由内核强制，
    ''' 那类场合同样是"已请求但未启用"。TrueHDR 的能力探测没有独立读数可报
    ''' （内核把"探测读回 1"折进了 生效），所以这里不写"探测通过"之类的话，
    ''' 那等于替内核报一个它没报的数。</summary>
    Friend Shared Function 视频自动HDR图层文本(状态 As 原生视频自动HDR状态) As String
        If 状态.请求模式 = 0UI Then Return Nothing
        If 状态.生效 <> 0UI Then
            Dim 文本 = "已启用 · SDR → HDR10（驱动 TrueHDR）"
            If 状态.原因 = 10UI Then 文本 &= " · 帧率不足，建议关闭"
            Return 文本
        End If
        Return "未生效 · " & 视频自动HDR状态文本(状态)
    End Function


    Private 自动转正偏好 As Boolean = True

    ''' <summary>自动转正是否启用（默认 True）。关闭会把当前视图旋转归零；
    ''' 重新启用后由下一次打开媒体重新套用（内核在打开时读取源旋转）。</summary>
    Public Property 自动转正已启用 As Boolean
        Get
            Return 自动转正偏好
        End Get
        Set(值 As Boolean)
            自动转正偏好 = 值
            If Not 值 Then 设置视图旋转(0UI)
        End Set
    End Property

    ''' <summary>手动旋转：R = 顺时针 90°，Shift+R = 逆时针 90°。
    ''' 手动值覆盖自动值，直到用户按 R 转满一圈或重新打开媒体。</summary>
    Public Sub 手动旋转(顺时针 As Boolean)
        Dim 当前 = 本机旋转
        设置视图旋转(If(顺时针, (当前 + 1UI) Mod 4UI, (当前 + 3UI) Mod 4UI))
    End Sub

    ''' <summary>图片模式：设置缩放与平移。缩放=1 表示适应窗口。</summary>
    Public Sub 设置视图变换(缩放 As Single, 水平平移 As Single, 垂直平移 As Single)
        If Not Single.IsFinite(缩放) OrElse 缩放 <= 0.0F OrElse
            Not Single.IsFinite(水平平移) OrElse Not Single.IsFinite(垂直平移) Then
            Throw New ArgumentOutOfRangeException(NameOf(缩放))
        End If
        检查结果(播放器原生接口.FFF3FP_SetViewTransform(取得句柄(), 缩放, 水平平移, 垂直平移))
    End Sub

    ''' <summary>按客户区像素增量平移，保留内核光标缩放后的视图状态。</summary>
    Public Function 平移视图(水平位移 As Single, 垂直位移 As Single) As Boolean
        If Not Single.IsFinite(水平位移) OrElse Not Single.IsFinite(垂直位移) Then
            Throw New ArgumentOutOfRangeException(NameOf(水平位移))
        End If
        Return 播放器原生接口.平移视图(取得句柄(), 水平位移, 垂直位移)
    End Function

    Public Function 读取图片缩放(ByRef 当前倍率 As Single, ByRef 最小倍率 As Single,
                             ByRef 最大倍率 As Single) As Boolean
        Return 播放器原生接口.读取图片缩放(取得句柄(), 当前倍率, 最小倍率, 最大倍率)
    End Function

    ''' <summary>交换链呈现计数（P0-2）。旧内核没有该导出时返回 ULong.MaxValue 哨兵。</summary>
    Public Function 读取呈现计数() As ULong
        Return 播放器原生接口.读取呈现计数(取得句柄())
    End Function

    ''' <summary>图片模式：以光标为锚做一次缩放步进（放大 1.25 / 缩小 0.8）。
    ''' 锚点按客户区归一化到 [0,1]，由内核保持该点下的画面内容不动。
    ''' 成功时 结果缩放 返回缩放后的绝对值，便于宿主同步本地缓存。
    ''' 成功时 结果缩放 按源像素计，1 表示原生尺寸。
    ''' 返回 False 表示当前内核没有该导出，调用方应回退。</summary>
    Public Function 光标锚定缩放(倍数 As Single, 锚点水平 As Single, 锚点垂直 As Single,
                                  ByRef 结果缩放 As Single) As Boolean
        If Not Single.IsFinite(倍数) OrElse 倍数 <= 0.0F OrElse
            Not Single.IsFinite(锚点水平) OrElse Not Single.IsFinite(锚点垂直) Then
            Throw New ArgumentOutOfRangeException(NameOf(倍数))
        End If
        Dim 调用 = 播放器原生接口.取光标锚定缩放委托()
        If 调用 Is Nothing Then Return False
        ' 把结果缩放的接收位置钉住，避免 GC 在调用期间移动它。
        Dim 缓冲(0) As Single
        Dim 句柄 = GCHandle.Alloc(缓冲, GCHandleType.Pinned)
        Try
            检查结果(调用(取得句柄(), 倍数, 锚点水平, 锚点垂直, 句柄.AddrOfPinnedObject()))
            结果缩放 = 缓冲(0)
        Finally
            句柄.Free()
        End Try
        Return True
    End Function

    ' 视口封顶开关（API 16 新增导出）：开启后适配盒不超过源原生尺寸，缩放值就是绝对的
    ' 屏幕:视频 像素比。内核把这一偏好存在渲染器里，设备重建后不丢，所以不必在恢复路径重发。
    ' 旧内核没有该导出时返回 False，调用方继续走窗口尺寸逻辑。
    Public Function 尝试设置原生尺寸封顶(开启 As Boolean) As Boolean
        Return 播放器原生接口.尝试设置原生尺寸封顶(取得句柄(), 开启)
    End Function

    ''' <summary>图片模式：读取帧数、动画标志、EXIF 旋转、源格式位深、ICC 大小与色彩信息。
    ''' 当前媒体不支持图片信息时返回 Nothing。</summary>
    Friend Function 取图片信息() As 原生图片信息?
        Dim 信息 As New 原生图片信息 With {
            .大小 = CUInt(Marshal.SizeOf(GetType(原生图片信息))),
            .版本 = 20UI
        }
        Dim 结果 = 播放器原生接口.FFF3FP_GetImageInfo(取得句柄(), 信息)
        ' "不支持"是正常回落，不当作错误：调用方只关心"是不是动图"，读不到就按不是处理。
        If 结果 = 原生播放器结果.不支持 Then Return Nothing
        检查结果(结果)
        Return 信息
    End Function

    ''' <summary>读取 ICC 配置结构化报告（单行 JSON）。无 ICC 时内核返回 {"status":"absent"}。
    ''' 任何原生异常或旧内核缺导出时返回空串并写 Debug，不抛给调用方。</summary>
    Friend Function 取ICC信息() As String
        Try
            Return 读取原生文本(AddressOf 播放器原生接口.FFF3FP_GetIccProfileInfo)
        Catch ex As Exception
            Return String.Empty
        End Try
    End Function
    ' 色彩模块实例与床渲染插槽共用同一份映射。
    Private ReadOnly 色彩模块锁 As New Object()
    Private 色彩模块实例 As 外部模块实例
    ' 1 = 当前媒体的注入泵已在新流绑定后重新启动，模块状态属于当前媒体。
    ' 0 = 打开中/早期泵（可能读到上一部片尚未拆除的状态）或已停泵；
    ' 此时内容描述、峰值和合成文本一律不向 HUD 提供，避免旧片标签跨文件残留。
    Private 色彩变换结果就绪 As Integer
    Private 音频插槽已装 As Boolean
    Private ReadOnly 音频插槽锁 As New Object()
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Sub 释放音频上下文(上下文 As IntPtr)

    ''' <summary>把外部床渲染表交给内核；缺席、未解锁或内核拒绝时保持矩阵折叠。</summary>
    Private Sub 安装音频渲染插槽()
        SyncLock 音频插槽锁
            安装音频渲染插槽核心()
        End SyncLock
    End Sub

    Private Sub 安装音频渲染插槽核心()
        If Volatile.Read(空间音频已启用) = 0 OrElse 音频插槽已装 OrElse 色彩模块实例 Is Nothing Then Return
        Dim 原因 As String = Nothing
        Dim 表 = 色彩模块实例.尝试取音频渲染表(原因)
        If Not 表.HasValue Then
            Return
        End If
        Dim 本地表 = 表.Value
        Dim 钉住 = GCHandle.Alloc(本地表, GCHandleType.Pinned)
        Dim 已交给内核 As Boolean
        Try
            Dim 结果 = 播放器原生接口.FFF3FP_SetAudioRenderPlug(取得句柄(), 钉住.AddrOfPinnedObject())
            If 结果 = 原生播放器结果.成功 Then
                已交给内核 = True
                音频插槽已装 = True
                ' 只有内核确实接受之后才转移所有权；握手得到表本身不转移。
                色彩模块实例?.标记音频表所有权已转移()
            Else
            End If
        Finally
            钉住.Free()
            ' 只有成功装载才转移上下文所有权；拒绝或异常时由调用方归还。
            If Not 已交给内核 AndAlso 本地表.释放 <> IntPtr.Zero AndAlso 本地表.上下文 <> IntPtr.Zero Then
                Marshal.GetDelegateForFunctionPointer(Of 释放音频上下文)(本地表.释放).Invoke(本地表.上下文)
            End If
        End Try
    End Sub

    Friend Sub 设置音频响度(配置 As 设置)
        If Not 播放器原生接口.支持音频响度设置 Then Return
        检查结果(播放器原生接口.FFF3FP_SetAudioLoudness(取得句柄(), 配置.启用音频响度标准化,
            配置.音频目标响度, 配置.音频动态范围))
    End Sub

    Public Sub 设置音频效果(启用空间音频 As Boolean, 启用单声道音频 As Boolean)
        SyncLock 音频插槽锁
            设置空间音频(启用空间音频 AndAlso Not 启用单声道音频)
            检查结果(播放器原生接口.FFF3FP_SetMonoAudio(取得句柄(), If(启用单声道音频, 1UI, 0UI)))
        End SyncLock
    End Sub

    Public Sub 设置空间音频(启用 As Boolean)
        SyncLock 音频插槽锁
            Volatile.Write(空间音频已启用, If(启用, 1, 0))
            If 启用 Then
                安装音频渲染插槽核心()
            ElseIf 音频插槽已装 Then
                检查结果(播放器原生接口.FFF3FP_SetAudioRenderPlug(取得句柄(), IntPtr.Zero))
                音频插槽已装 = False
            End If
        End SyncLock
    End Sub

    ''' <summary>插槽读数：0/1 + 已渲染与已拒绝帧数。给信息层与测试用，不抛。</summary>
    Public Function 读取音频渲染插槽状态() As (生效 As Integer, 已渲染帧数 As ULong, 已拒绝帧数 As ULong)
        Dim 生效UI As UInteger
        Dim 已渲染 As ULong, 已拒绝 As ULong
        Try
            播放器原生接口.FFF3FP_GetAudioRenderPlugState(取得句柄(), 生效UI, IntPtr.Zero, 0UI, 已渲染, 已拒绝)
        Catch ex As EntryPointNotFoundException
            Return (0UL, 0UL, 0UL)
        End Try
        Return (CInt(生效UI), 已渲染, 已拒绝)
    End Function

    ''' <summary>双耳策略：0=自动（端点形态判定）1=强制双耳 2=强制立体声。
    ''' 与"空间音频总开关"是两层：总开关决定插槽装不装，策略决定床走不走双耳。
    ''' 旧内核没有这条导出时静默忽略——徽章因"不可用"而不出现，不会假绿。</summary>
    Public Sub 设置双耳策略(策略 As UInteger)
        Try
            检查结果(播放器原生接口.FFF3FP_SetAudioBinauralPolicy(取得句柄(), 策略))
        Catch ex As EntryPointNotFoundException
        End Try
    End Sub

    ''' <summary>双耳状态回读。可用=插槽已装且端点是 2 声道；期望=策略与端点形态
    ''' 合起来是否该双耳化。旧内核缺席时返回"不可用"，调用方据此隐藏控件。</summary>
    Public Function 读取双耳状态() As 双耳状态
        Dim 策略 As UInteger, 形态 As UInteger, 期望 As UInteger, 可用UI As UInteger
        Try
            Dim 结果 = 播放器原生接口.FFF3FP_GetAudioBinauralStatus(取得句柄(), 策略, 形态, 期望, 可用UI)
            If 结果 <> 原生播放器结果.成功 Then Return 双耳状态.不可用
        Catch ex As EntryPointNotFoundException
            Return 双耳状态.不可用
        End Try
        Return New 双耳状态(CType(Math.Min(策略, 2UI), 双耳策略), 形态, 期望 <> 0UI, 可用UI <> 0UI)
    End Function

    ' 音频源码直通：表由模块产出，宿主整张交内核；缺席或未解锁时静默。
    Private 直通插槽已装 As Boolean
    Private ReadOnly 直通插槽锁 As New Object()
    Private 音频直通模式偏好 As UInteger = 0UI   ' 0=自动 1=强制 2=关

    ''' <summary>把外部音频直通表交给内核；缺席、未解锁或内核拒绝时保持解码路径。</summary>
    Private Sub 安装音频直通插槽()
        SyncLock 直通插槽锁
            安装音频直通插槽核心()
        End SyncLock
    End Sub

    Private Sub 安装音频直通插槽核心()
        If 音频直通模式偏好 = 2UI OrElse 直通插槽已装 OrElse 色彩模块实例 Is Nothing Then Return
        ' 内核不支持这组导出时整条直通通路缺席。
        If Not 播放器原生接口.支持音频直通 Then Return
        Dim 原因 As String = Nothing
        Dim 表 = 色彩模块实例.尝试取音频直通表(原因)
        If Not 表.HasValue Then
            Return
        End If
        Dim 本地表 = 表.Value
        Dim 钉住 = GCHandle.Alloc(本地表, GCHandleType.Pinned)
        Dim 已交给内核 As Boolean
        Try
            ' 偏好先于表：内核收到表后按当前偏好决定下一次轨开启是否接管。
            检查结果(播放器原生接口.FFF3FP_SetAudioPassthroughMode(取得句柄(), 音频直通模式偏好))
            Dim 结果 = 播放器原生接口.FFF3FP_SetAudioPassthroughApi(取得句柄(), 钉住.AddrOfPinnedObject())
            If 结果 = 原生播放器结果.成功 Then
                已交给内核 = True
                直通插槽已装 = True
                色彩模块实例?.标记直通表所有权已转移()
            Else
            End If
        Finally
            钉住.Free()
            ' 内核拒收时归还模块上下文，避免无主表钉住映射。
            If Not 已交给内核 AndAlso 本地表.释放 <> IntPtr.Zero AndAlso 本地表.上下文 <> IntPtr.Zero Then
                Marshal.GetDelegateForFunctionPointer(Of 释放音频上下文)(本地表.释放).Invoke(本地表.上下文)
            End If
        End Try
    End Sub

    ''' <summary>设置音频直通偏好；模块表随开关装卸。</summary>
    Public Sub 设置音频直通模式(模式 As UInteger)
        If 模式 > 2UI Then Throw New ArgumentOutOfRangeException(NameOf(模式))
        SyncLock 直通插槽锁
            音频直通模式偏好 = 模式
            If 取得句柄() Is Nothing Then Return
            If Not 播放器原生接口.支持音频直通 Then Return
            Try
                检查结果(播放器原生接口.FFF3FP_SetAudioPassthroughMode(取得句柄(), 模式))
            Catch ex As EntryPointNotFoundException
                ' 旧内核没有这一导出：整条直通通路缺席，静默保持现网行为。
                Return
            End Try
            If 模式 = 2UI AndAlso 直通插槽已装 Then
                检查结果(播放器原生接口.FFF3FP_SetAudioPassthroughApi(取得句柄(), IntPtr.Zero))
                直通插槽已装 = False
            ElseIf 模式 <> 2UI AndAlso Not 直通插槽已装 Then
                安装音频直通插槽核心()
            End If
        End SyncLock
    End Sub

    ''' <summary>直通读数：生效、模式、编解码、模块名与突发数。</summary>
    Public Function 读取音频直通状态() As (生效 As Integer, 模式 As UInteger, 编解码 As UInteger,
                                            名称 As String, 突发数 As ULong)
        Dim 生效UI As UInteger, 模式UI As UInteger, 编解码UI As UInteger, 突发 As ULong
        Dim 名称缓冲 As IntPtr = IntPtr.Zero
        If Not 播放器原生接口.支持音频直通 Then Return (0, 0UI, 0UI, String.Empty, 0UL)
        Try
            ' 名称是 UTF-8；按现有导出的截断契约，容量给足即可，读不到保持空串。
            名称缓冲 = Marshal.AllocCoTaskMem(256)
            播放器原生接口.FFF3FP_GetAudioPassthroughState(取得句柄(), 生效UI, 模式UI, 编解码UI,
                                                            名称缓冲, 256UI, 突发)
            Dim 名称 As String = String.Empty
            If 生效UI <> 0UI Then
                名称 = Marshal.PtrToStringUTF8(名称缓冲)
                If 名称 Is Nothing Then 名称 = String.Empty
            End If
            Return (CInt(生效UI), 模式UI, 编解码UI, 名称, 突发)
        Catch ex As EntryPointNotFoundException
            Return (0, 0UI, 0UI, String.Empty, 0UL)
        Finally
            If 名称缓冲 <> IntPtr.Zero Then Marshal.FreeCoTaskMem(名称缓冲)
        End Try
    End Function

    Public Sub 设置音频端点(端点标识 As String)
        Dim 指针 = IntPtr.Zero
        Try
            If Not String.IsNullOrWhiteSpace(端点标识) Then
                指针 = Marshal.StringToCoTaskMemUTF8(端点标识)
            End If
            ' 空指针是原生 API 的“跟随 Windows 默认输出设备”契约。
            检查结果(播放器原生接口.FFF3FP_SetAudioEndpoint(取得句柄(), 指针))
        Finally
            If 指针 <> IntPtr.Zero Then Marshal.FreeCoTaskMem(指针)
        End Try
    End Sub
    Public Sub 设置WASAPI独占模式(独占 As Boolean)
        检查结果(播放器原生接口.FFF3FP_SetAudioExclusiveMode(取得句柄(), If(独占, 1UI, 0UI)))
    End Sub
    Public Sub 设置播放速度(速度 As Double)
        检查结果(播放器原生接口.FFF3FP_SetPlaybackRate(取得句柄(), 速度))
    End Sub

    Public Sub 设置音量(音量 As Single, Optional 静音 As Boolean = False)
        If Not Single.IsFinite(音量) OrElse 音量 < 0 OrElse 音量 > 1 Then Throw New ArgumentOutOfRangeException(NameOf(音量))
        检查结果(播放器原生接口.FFF3FP_SetVolume(取得句柄(), 音量, If(静音, 1UI, 0UI)))
    End Sub

    Public Sub 设置定时文字图层(画布大小 As Size, 命令 As IReadOnlyList(Of 定时文字命令),
                           序号 As ULong, 目标帧率 As Single)
        设置定时文字图层核心(画布大小, 命令, 序号, 目标帧率, 原生定时文字图层槽位.字幕)
    End Sub

    Public Sub 设置弹幕图层(画布大小 As Size, 命令 As IReadOnlyList(Of 定时文字命令),
                         序号 As ULong, 目标帧率 As Single)
        设置定时文字图层核心(画布大小, 命令, 序号, 目标帧率, 原生定时文字图层槽位.弹幕)
    End Sub

    Public Sub 设置播放器信息图层(画布大小 As Size, 命令 As IReadOnlyList(Of 定时文字命令),
                              序号 As ULong, 目标帧率 As Single)
        设置定时文字图层核心(画布大小, 命令, 序号, 目标帧率, 原生定时文字图层槽位.播放器信息)
    End Sub

    Public Sub 设置歌词图层(画布大小 As Size, 命令 As IReadOnlyList(Of 定时文字命令),
                       序号 As ULong, 目标帧率 As Single, 呈现设置 As 歌词呈现设置)
        If Not Single.IsFinite(呈现设置.模糊半径) OrElse 呈现设置.模糊半径 < 1.0F OrElse
            呈现设置.模糊半径 > 96.0F OrElse 呈现设置.模糊次数 < 0 OrElse
            呈现设置.模糊次数 > 5 OrElse 呈现设置.下采样倍率 < 1 OrElse
            呈现设置.下采样倍率 > 16 OrElse
            Not Single.IsFinite(呈现设置.封面区域宽度百分比) OrElse
            Not Single.IsFinite(呈现设置.歌词区域宽度百分比) OrElse
            呈现设置.封面区域宽度百分比 <= 0.0F OrElse
            呈现设置.歌词区域宽度百分比 <= 0.0F OrElse
            Not Single.IsFinite(呈现设置.封面左内边距百分比) OrElse
            Not Single.IsFinite(呈现设置.封面右内边距百分比) OrElse
            Not Single.IsFinite(呈现设置.封面垂直内边距百分比) OrElse
            呈现设置.封面左内边距百分比 < 0.0F OrElse
            呈现设置.封面左内边距百分比 >= 50.0F OrElse
            呈现设置.封面右内边距百分比 < 0.0F OrElse
            呈现设置.封面右内边距百分比 >= 50.0F OrElse
            呈现设置.封面垂直内边距百分比 < 0.0F OrElse
            呈现设置.封面垂直内边距百分比 >= 50.0F Then
            Throw New ArgumentOutOfRangeException(NameOf(呈现设置))
        End If
        设置定时文字图层核心(画布大小, 命令, 序号, 目标帧率,
                            原生定时文字图层槽位.歌词, 呈现设置)
    End Sub

    Private Sub 设置定时文字图层核心(画布大小 As Size, 命令 As IReadOnlyList(Of 定时文字命令),
                                序号 As ULong, 目标帧率 As Single,
                                图层槽位 As 原生定时文字图层槽位,
                                Optional 呈现设置 As 歌词呈现设置? = Nothing)
        If 画布大小.Width <= 0 OrElse 画布大小.Height <= 0 Then Throw New ArgumentOutOfRangeException(NameOf(画布大小))
        If Not Single.IsFinite(目标帧率) OrElse 目标帧率 < 1.0F OrElse 目标帧率 > 240.0F Then
            Throw New ArgumentOutOfRangeException(NameOf(目标帧率))
        End If
        ArgumentNullException.ThrowIfNull(命令)
        SyncLock 定时文字提交锁
            ' 此缓冲和 UTF-8 指针只为同步 P/Invoke 提供稳定地址。原生层必须在返回前
            ' 深拷贝命令；不得保留这些地址。缓存有界，避免 60 Hz 弹幕提交反复分配。
            确保定时文字原生容量(命令.Count)
            定时文字临时指针.Clear()
            定时文字位图固定句柄.Clear()
            Try
                For index = 0 To 命令.Count - 1
                    Dim source = 命令(index)
                    ArgumentNullException.ThrowIfNull(source)
                    Dim value As New 原生定时文字命令 With {
                        .大小 = 原生定时文字命令大小, .版本 = 20UI,
                        .类型 = If(source.是位图, 原生定时文字命令类型.位图, 原生定时文字命令类型.文字),
                        .标志 = CType(CUInt(source.样式), 原生定时文字标志),
                        .X = source.X, .Y = source.Y, .宽度 = source.宽度, .高度 = source.高度,
                        .前景色ARGB = source.前景色ARGB, .描边色ARGB = source.描边色ARGB,
                        .字号 = source.字号, .描边宽度 = source.描边宽度,
                        .阴影色ARGB = source.阴影色ARGB,
                        .阴影X偏移 = source.阴影X偏移, .阴影Y偏移 = source.阴影Y偏移,
                        .水平对齐 = CType(CUInt(source.水平对齐), 原生定时文字对齐),
                        .垂直对齐 = CType(CUInt(source.垂直对齐), 原生定时文字对齐),
                        .内容标识 = source.内容标识}
                    If source.是位图 Then
                        ArgumentNullException.ThrowIfNull(source.位图像素BGRA)
                        Dim pinned = GCHandle.Alloc(source.位图像素BGRA, GCHandleType.Pinned)
                        定时文字位图固定句柄.Add(pinned)
                        value.位图BGRA = pinned.AddrOfPinnedObject()
                        value.位图宽度 = CUInt(source.位图宽度)
                        value.位图高度 = CUInt(source.位图高度)
                        value.位图行跨度 = CUInt(source.位图行跨度)
                        value.位图字节数 = CUInt(source.位图像素BGRA.Length)
                    Else
                        value.文本UTF8 = 取得定时文字UTF8指针(If(source.文本, String.Empty))
                        value.字体UTF8 = 取得定时文字UTF8指针(If(source.字体, String.Empty))
                    End If
                    定时文字原生缓冲(index) = value
                Next
                Dim layer As New 原生定时文字图层 With {
                    .大小 = 原生定时文字图层大小, .版本 = 20UI,
                    .画布宽度 = CUInt(画布大小.Width), .画布高度 = CUInt(画布大小.Height),
                    .命令数 = CUInt(命令.Count), .图层槽位 = 图层槽位, .序号 = 序号,
                    .命令 = If(命令.Count = 0, IntPtr.Zero, 定时文字原生缓冲句柄.AddrOfPinnedObject()),
                    .目标帧率 = 目标帧率}
                If 呈现设置.HasValue Then
                    Dim settings = 呈现设置.Value
                    layer.封面毛玻璃半径 = settings.模糊半径
                    layer.封面毛玻璃次数 = CUInt(settings.模糊次数)
                    layer.封面毛玻璃下采样倍率 = CUInt(settings.下采样倍率)
                    layer.封面毛玻璃遮罩颜色ARGB = settings.遮罩颜色ARGB
                    layer.封面区域宽度百分比 = settings.封面区域宽度百分比
                    layer.歌词区域宽度百分比 = settings.歌词区域宽度百分比
                    layer.封面区域左内边距百分比 = settings.封面左内边距百分比
                    layer.封面区域垂直内边距百分比 = settings.封面垂直内边距百分比
                    layer.封面区域右内边距百分比 = settings.封面右内边距百分比
                End If
                检查结果(播放器原生接口.FFF3FP_SetTimedTextLayer(取得句柄(), layer))
            Finally
                For Each pinned In 定时文字位图固定句柄
                    If pinned.IsAllocated Then pinned.Free()
                Next
                For Each pointer In 定时文字临时指针
                    If pointer <> IntPtr.Zero Then Marshal.FreeCoTaskMem(pointer)
                Next
                定时文字位图固定句柄.Clear()
                定时文字临时指针.Clear()
            End Try
        End SyncLock
    End Sub

    Private Sub 确保定时文字原生容量(所需 As Integer)
        If 所需 <= 定时文字原生缓冲.Length Then Return
        Dim capacity = Math.Max(16, 定时文字原生缓冲.Length)
        While capacity < 所需
            capacity *= 2
        End While
        If 定时文字原生缓冲句柄.IsAllocated Then 定时文字原生缓冲句柄.Free()
        ReDim 定时文字原生缓冲(capacity - 1)
        定时文字原生缓冲句柄 = GCHandle.Alloc(定时文字原生缓冲, GCHandleType.Pinned)
    End Sub

    Private Function 取得定时文字UTF8指针(值 As String) As IntPtr
        Dim pointer As IntPtr
        If 定时文字UTF8缓存.TryGetValue(值, pointer) Then Return pointer
        pointer = Marshal.StringToCoTaskMemUTF8(值)
        If 定时文字UTF8缓存.Count < 定时文字UTF8缓存上限 Then
            定时文字UTF8缓存.Add(值, pointer)
        Else
            定时文字临时指针.Add(pointer)
        End If
        Return pointer
    End Function

    Friend Function 实际渲染引擎() As 播放器渲染引擎?
        Return 播放器原生接口.读取渲染后端(句柄)
    End Function

    Public ReadOnly Property 当前定时文字状态 As 定时文字状态
        Get
            Return 读取定时文字状态(AddressOf 播放器原生接口.FFF3FP_GetTimedTextStatus)
        End Get
    End Property

    Public ReadOnly Property 当前弹幕状态 As 定时文字状态
        Get
            Return 读取定时文字状态(AddressOf 播放器原生接口.FFF3FP_GetDanmakuStatus)
        End Get
    End Property

    Public ReadOnly Property 当前歌词状态 As 定时文字状态
        Get
            Return 读取定时文字状态(AddressOf 播放器原生接口.FFF3FP_GetLyricsStatus)
        End Get
    End Property

    Private Delegate Function 定时文字状态调用(句柄 As 播放器原生句柄, ByRef 值 As 原生定时文字状态) As 原生播放器结果

    Private Function 读取定时文字状态(调用 As 定时文字状态调用) As 定时文字状态
        Dim 值 As New 原生定时文字状态 With {.大小 = 原生定时文字状态大小, .版本 = 20UI}
        检查结果(调用(取得句柄(), 值))
        Return New 定时文字状态(值)
    End Function

    ''' <summary>播放器当下状态的快照 —— 语义就是"每次读都是最新的"，所以必须每次现取，绝不能缓存。</summary>
    ''' <remarks>命中 .NET 11 的 WFO2000（getter 内构造新引用实例），已在 .editorconfig 中按本文件作用域抑制；理由见那里。</remarks>
    Public ReadOnly Property 当前快照 As 播放器快照
        Get
            Dim 值 As New 原生播放器快照 With {.大小 = 原生播放器快照大小, .版本 = 原生播放器快照版本}
            检查结果(播放器原生接口.FFF3FP_GetSnapshot(取得句柄(), 值))
            Return New 播放器快照(值)
        End Get
    End Property

    Public Function 读取视频输出原始像素(X As Integer, Y As Integer) As 视频输出原始像素
        If X < 0 Then Throw New ArgumentOutOfRangeException(NameOf(X))
        If Y < 0 Then Throw New ArgumentOutOfRangeException(NameOf(Y))
        Dim 值 As New 原生视频像素探针 With {
            .大小 = 原生视频像素探针大小,
            .版本 = 20UI, .X = CUInt(X), .Y = CUInt(Y)}
        检查结果(播放器原生接口.FFF3FP_ReadVideoPixel(取得句柄(), 值))
        Return New 视频输出原始像素(值)
    End Function

    Public Function 读取视频输出像素(X As Integer, Y As Integer) As Color
        Dim 值 = 读取视频输出原始像素(X, Y)
        Return Color.FromArgb(通道到字节(值.Alpha), 通道到字节(值.红),
                              通道到字节(值.绿), 通道到字节(值.蓝))
    End Function

    Private Shared Function 通道到字节(值 As Single) As Integer
        Return CInt(Math.Round(Math.Clamp(值, 0.0F, 1.0F) * 255.0F))
    End Function

    Public Function 读取音频峰值() As Single()
        Dim 值 = 读取原生音频峰值()
        Dim 数量 = Math.Min(CInt(值.声道数), 8)
        Return {值.峰值1, 值.峰值2, 值.峰值3, 值.峰值4, 值.峰值5, 值.峰值6, 值.峰值7, 值.峰值8}.Take(数量).ToArray()
    End Function

    Public Function 读取输入音频峰值() As Single()
        Dim 值 = 读取原生音频峰值()
        Dim 数量 = Math.Min(CInt(值.输入声道数), 8)
        Return 值.输入峰值.Take(数量).ToArray()
    End Function

    Private Function 读取原生音频峰值() As 原生音频峰值
        Dim 值 As New 原生音频峰值 With {
            .大小 = 原生音频峰值大小, .版本 = 20UI, .输入峰值 = New Single(7) {}}
        检查结果(播放器原生接口.FFF3FP_GetAudioPeakLevels(取得句柄(), 值))
        Return 值
    End Function

    Public ReadOnly Property 当前媒体信息 As 媒体信息
        Get
            Dim JSON = 读取原生文本(AddressOf 播放器原生接口.FFF3FP_GetMediaInfo)
            If String.IsNullOrWhiteSpace(JSON) Then Return Nothing
            Dim 信息 = JsonSerializer.Deserialize(Of 媒体信息)(JSON)
            ' 旧 hdrDp* 键 → 新 reserved* 键的读取兼容回填（新键优先，旧键兜底）。
            媒体流信息.回填旧版保留键(信息, JSON)
            Dim 快照 = 当前快照
            Dim 当前视频 = 信息?.流.FirstOrDefault(Function(流) 流.索引 = 快照.当前视频流 AndAlso 流.类型 = "video")
            If 当前视频 IsNot Nothing Then
                ' 原生媒体 JSON 缓存静态信息；逐帧处理结果以实时快照为准。
                ' 内核报告变换是否生效，宿主报告模块是否可用。已装载的会话无需再次握手。
                当前视频.外部色彩变换已启用 = 快照.HDR处理路径 = HDR处理路径.外部色彩变换
                当前视频.外部色彩变换可用 = 色彩模块实例 IsNot Nothing OrElse 外部模块接口.模块在盘上()
                当前视频.动态HDR元数据 = 快照.动态HDR元数据有效
                当前视频.HDR回退 = 快照.HDR回退有效
                If 当前视频.HDR10Plus应用版本 < 0 AndAlso
                   快照.动态HDR元数据应用版本 >= 0 AndAlso 快照.动态HDR元数据应用版本 < 255 Then
                    当前视频.HDR10Plus应用版本 = 快照.动态HDR元数据应用版本
                End If
            End If
            Return 信息
        End Get
    End Property

    Public ReadOnly Property 最后错误消息 As String
        Get
            Return 读取原生文本(AddressOf 播放器原生接口.FFF3FP_GetLastError)
        End Get
    End Property

    ''' <summary>本次播放期间内核记录的就地诊断（换行分隔 UTF-8）。
    ''' 只驻内存、不落盘；每次打开新媒体时由内核清空。</summary>
    Public ReadOnly Property 诊断记录 As String
        Get
            Return 读取原生文本(AddressOf 播放器原生接口.FFF3FP_GetDiagnosticNotices)
        End Get
    End Property

    Public ReadOnly Property 当前光盘状态 As 光盘状态
        Get
            Return JsonSerializer.Deserialize(Of 光盘状态)(读取原生文本(AddressOf 播放器原生接口.FFF3FP_GetDiscStatus))
        End Get
    End Property

    Public Sub 光盘导航(命令 As 光盘命令, Optional 参数 As Integer = 0, Optional Y As Integer = 0)
        检查结果(播放器原生接口.FFF3FP_DiscNavigate(取得句柄(), CInt(命令), 参数, Y))
    End Sub

    ''' <summary>离屏回读一帧（截图用）。内核不支持或没有画面时返回 Nothing。
    ''' 8 位返回 Format32bppArgb 位图；16 位返回 Format64bppArgb（线性 scRGB 半浮点，
    ''' 1.0 = 80 nits），由调用方决定如何映射/保存。
    ''' ⚠ 与屏幕抓取不同：这不依赖窗口可见，被遮挡或最小化时同样正确。</summary>
    Public Function 读取原始帧() As Bitmap
        If Not 播放器原生接口.支持帧回读 Then Return Nothing
        Dim 宽 As UInteger = 0UI, 高 As UInteger = 0UI
        If Not 播放器原生接口.取帧尺寸(取得句柄(), 宽, 高) Then Return Nothing
        ' 先按 8 位问；若交换链是 16 位（HDR/广色域 SDR），改按 16 位取，避免量化丢精度。
        Dim 位深 As UInteger = If(当前快照.视频输出位深度 >= 16, 16UI, 8UI)
        Dim 每像素 = If(位深 = 16UI, 8UI, 4UI)
        Dim 字节数 = CULng(宽) * 高 * 每像素
        If 字节数 = 0UL OrElse 字节数 > 268435456UL Then Return Nothing   ' 上限 256 MB
        Dim 缓冲(CInt(字节数) - 1) As Byte
        Dim 固定 = GCHandle.Alloc(缓冲, GCHandleType.Pinned)
        Try
            Dim 实际宽 = 宽, 实际高 = 高, 实际位深 = 位深
            If Not 播放器原生接口.复制帧(取得句柄(), 固定.AddrOfPinnedObject(),
                                          CUInt(缓冲.Length), 实际宽, 实际高, 实际位深) Then Return Nothing
            Dim 像素格式 = If(实际位深 = 16UI, Imaging.PixelFormat.Format64bppArgb,
                                                Imaging.PixelFormat.Format32bppArgb)
            Using 临时 As New Bitmap(CInt(实际宽), CInt(实际高),
                                     CInt(CULng(实际宽) * If(实际位深 = 16UI, 8UI, 4UI)),
                                     像素格式, 固定.AddrOfPinnedObject())
                ' Clone 出来，让位图不再依赖这块会被回收的缓冲。
                Return 临时.Clone(New Rectangle(0, 0, CInt(实际宽), CInt(实际高)), 像素格式)
            End Using
        Finally
            固定.Free()
        End Try
    End Function

    ''' <summary>把当前帧存为 JPEG XL 10 位 HDR 文件（Rec.2100 PQ、BT.2020、4:4:4，
    ''' 绝对 PQ 码——真实 HDR，不做色调映射）。HDR / 宽色域 scRGB 输出链可用；
    ''' 仅 HDR 输出链可用；SDR 链、内核缺 JXL 编码器或旧内核不支持时返回 False。</summary>
    Public Function 保存原始帧为Jxl(路径 As String) As Boolean
        If String.IsNullOrWhiteSpace(路径) Then Return False
        If Not 播放器原生接口.支持帧回读 Then Return False
        Return 播放器原生接口.保存截图Jxl(取得句柄(), 路径)
    End Function

    ''' <summary>在同一锁定缓存帧上保存 JPEG XL，并经既有 SDR 回读路径返回配对 PNG。</summary>
    Public Function 保存原始帧为Jxl并读取同帧Png(路径 As String) As Bitmap
        If String.IsNullOrWhiteSpace(路径) Then Return Nothing
        Dim 宽 As UInteger = 0UI, 高 As UInteger = 0UI
        Dim 结果 = 播放器原生接口.保存截图Jxl并复制Png(
            取得句柄(), 路径, IntPtr.Zero, 0UI, 宽, 高)
        If 结果 <> 原生播放器结果.缓冲区不足 Then Return Nothing

        Dim 字节数 As UInteger
        If Not 尝试计算同帧截图缓冲区大小(宽, 高, 字节数) Then Return Nothing
        Dim 缓冲(CInt(字节数) - 1) As Byte
        Dim 固定 = GCHandle.Alloc(缓冲, GCHandleType.Pinned)
        Try
            Dim 实际宽 = 宽, 实际高 = 高
            结果 = 播放器原生接口.保存截图Jxl并复制Png(
                取得句柄(), 路径, 固定.AddrOfPinnedObject(), 字节数, 实际宽, 实际高)
            If 结果 <> 原生播放器结果.成功 OrElse 实际宽 <> 宽 OrElse 实际高 <> 高 Then Return Nothing
            Using 临时 As New Bitmap(CInt(宽), CInt(高), CInt(CULng(宽) * 4UL),
                                     Imaging.PixelFormat.Format32bppArgb, 固定.AddrOfPinnedObject())
                Return 临时.Clone(New Rectangle(0, 0, CInt(宽), CInt(高)),
                    Imaging.PixelFormat.Format32bppArgb)
            End Using
        Finally
            固定.Free()
        End Try
    End Function

    ''' <summary>验证源分辨率 BGRA 缓冲尺寸，限制到 256 MiB 并避免托管数组长度溢出。</summary>
    Friend Shared Function 尝试计算同帧截图缓冲区大小(宽 As UInteger, 高 As UInteger,
                                                ByRef 字节数 As UInteger) As Boolean
        字节数 = 0UI
        If 宽 = 0UI OrElse 高 = 0UI OrElse 宽 > Integer.MaxValue OrElse 高 > Integer.MaxValue Then
            Return False
        End If
        Dim 像素数 = CULng(宽) * 高
        If 像素数 > 67108864UL Then Return False
        字节数 = CUInt(像素数 * 4UL)
        Return 字节数 > 0UI
    End Function

    Public Function 读取SDR合成帧(Optional 仅光盘层 As Boolean = False) As Bitmap
        Dim 宽, 高 As UInteger
        Dim 模式 = If(仅光盘层, 1UI, 0UI)
        Dim 结果 = 播放器原生接口.FFF3FP_CopySdrFrame(取得句柄(), IntPtr.Zero, 0, 宽, 高, 模式)
        If 结果 <> 原生播放器结果.缓冲区不足 Then 检查结果(结果)
        If 宽 = 0 OrElse 高 = 0 OrElse CULng(宽) * 高 > 16777216UL Then Throw New InvalidOperationException("帧尺寸无效。")
        Dim 字节(CInt(CULng(宽) * 高 * 4) - 1) As Byte
        Dim 固定 = GCHandle.Alloc(字节, GCHandleType.Pinned)
        Try
            检查结果(播放器原生接口.FFF3FP_CopySdrFrame(取得句柄(), 固定.AddrOfPinnedObject(), CUInt(字节.Length), 宽, 高, 模式))
            Using 临时 As New Bitmap(CInt(宽), CInt(高), CInt(宽 * 4), Imaging.PixelFormat.Format32bppPArgb, 固定.AddrOfPinnedObject())
                Return 临时.Clone(New Rectangle(0, 0, CInt(宽), CInt(高)), Imaging.PixelFormat.Format32bppPArgb)
            End Using
        Finally
            固定.Free()
        End Try
    End Function

    ''' <summary>色彩变换通路的诊断摘要（测试与日志用；通路未启动时答“未启动”）。</summary>
    Friend ReadOnly Property 色彩变换诊断 As String
        Get
            Dim 实例 = 色彩模块实例
            If 实例 Is Nothing Then Return "通路未启动（模块缺席、未装载或未解锁）"
            If Not 实例.处理器可用 Then Return "模块已装载（无自驱动注入面）"
            Dim 状态 As 注入状态 = Nothing
            If Not 实例.读取注入状态(状态) Then Return "模块已装载（注入快照不可读）"
            Return $"注入 {状态.注入帧数} 帧，未变 {状态.未变帧数} 帧，跳过 {状态.跳过帧数} 帧，" &
                   $"无据 {状态.无据帧数} 帧，末帧 {状态.末帧帧号}；泵 {If(状态.运行 <> 0UI, "运行中", "已停止")}"
        End Get
    End Property

    ''' <summary>色彩变换通路已读到的内容分类文本（模块泵产出；通路未跑 / 无分类时答空串）。</summary>
    Friend ReadOnly Property 色彩变换内容描述 As String
        Get
            ' 打开中/早期泵可能在旧媒体尚未拆除时读到旧片的流侧 DOVI 配置和帧环，
            ' 把 P5 等内容标签写进模块状态；新流绑定并重起泵之前不向显示层暴露。
            If Volatile.Read(色彩变换结果就绪) = 0 Then Return String.Empty
            Dim 实例 = 色彩模块实例
            If 实例 Is Nothing OrElse Not 实例.处理器可用 Then Return String.Empty
            Dim 状态 As 注入状态 = Nothing
            If Not 实例.读取注入状态(状态) Then Return String.Empty
            ' 泵停了就不再拿它最后一次写下的文本当"当前"：模块的 stop 不清状态，
            ' 余下的是一份冻结的读数。换文件时新会话的泵还没起，这里若不判运行位，
            ' 信息图层会把上一部片的内容等级接着显示下去（HDR 行的门控又是"等级非空
            ' 即成行"，于是 SDR 片源也会长出一整条 HDR 行）。
            If 状态.运行 = 0UI Then Return String.Empty
            Return 外部模块接口.注入文本(状态.内容文本字节)
        End Get
    End Property

    ''' <summary>色彩变换通路最近一帧的逐帧峰值（尼特；通路未跑答 -1，无模块峰值块答 0）。</summary>
    Friend ReadOnly Property 色彩变换外部峰值尼特 As Single
        Get
            ' 未就绪（打开中/早期泵）按"通路没在跑"处理，显示层粘滞位据此作废旧片峰值。
            If Volatile.Read(色彩变换结果就绪) = 0 Then Return -1F
            Dim 实例 = 色彩模块实例
            If 实例 Is Nothing OrElse Not 实例.处理器可用 Then Return 0F
            Dim 状态 As 注入状态 = Nothing
            If Not 实例.读取注入状态(状态) Then Return 0F
            ' -1 是"通路没在跑"，与 0"本帧无模块峰值块"分开：显示层的粘滞位靠 0 保末值
            ' （避免读数逐帧回跳），靠 -1 才敢作废 —— 泵死之后再指着旧读数说"逐帧"，
            ' 那是拿一个不再更新的数字冒充实时。
            If 状态.运行 = 0UI Then Return -1F
            Return 状态.末帧峰值尼特
        End Get
    End Property

    ''' <summary>模块自发布的残差合成状态行（模块自己的措辞，宿主原样显示不解释；
    ''' 通路未跑 / 模块没说时为空串）。取代旧宿主泵的"EL合成已见过"粘滞位——
    ''' 旧位是宿主对模块意图的转述，快照文本才是泵线程自己的连贯口径。</summary>
    Friend ReadOnly Property 色彩变换合成文本 As String
        Get
            If Volatile.Read(色彩变换结果就绪) = 0 Then Return String.Empty
            Dim 实例 = 色彩模块实例
            If 实例 Is Nothing OrElse Not 实例.处理器可用 Then Return String.Empty
            Dim 状态 As 注入状态 = Nothing
            If Not 实例.读取注入状态(状态) Then Return String.Empty
            ' 同 色彩变换内容描述：泵停后模块不清状态，冻结的措辞不能当现状显示。
            If 状态.运行 = 0UI Then Return String.Empty
            Return 外部模块接口.注入文本(状态.合成文本字节)
        End Get
    End Property

    Public Sub 释放() Implements IDisposable.Dispose
        SyncLock 色彩模块锁
            If Interlocked.Exchange(已释放, 1) <> 0 Then Return
            ' 只停本会话拥有的泵，在线程退出后再销毁原生会话句柄。
            If 色彩模块实例 IsNot Nothing AndAlso 句柄 IsNot Nothing Then
                色彩模块实例.停止处理器(句柄.DangerousGetHandle())
            End If
        End SyncLock
        释放取消源.Cancel()
        ' 两张裸表都先撤再销毁句柄：撤表会让内核对模块 context 调 destroy，而 destroy
        ' 的函数指针指向模块代码段——模块 Dispose（FreeLibrary）之前做才是安全的。
        Try
            If 句柄 IsNot Nothing Then 播放器原生接口.FFF3FP_SetAudioRenderPlug(句柄, IntPtr.Zero)
        Catch ex As Exception
            ' 撤渲染表失败不阻断会话清理（句柄销毁时内核析构路径还会再释放一次）。
        End Try
        Try
            If 句柄 IsNot Nothing Then 播放器原生接口.FFF3FP_SetAudioPassthroughApi(句柄, IntPtr.Zero)
        Catch ex As Exception
            ' 撤表失败不阻断会话清理（句柄销毁时内核析构路径还会再释放一次）。
        End Try
        ' 模块实例的 Dispose 是唯一会 FreeLibrary 的地方：停泵、撤表之后再做，否则
        ' 泵线程或内核渲染路径会继续拿着已卸载模块里的导出地址。所有权已转移的
        ' 实例会跳过 FreeLibrary，但读取路径已由 _已释放 关死。
        Try
            色彩模块实例?.Dispose()
        Catch ex As Exception
            ' 卸载失败不该阻断会话的其余清理（模块自己的 PROCESS_DETACH 会兜底）。
        End Try
        色彩模块实例 = Nothing
        SyncLock 定时文字提交锁
            句柄.Dispose()
            If 定时文字原生缓冲句柄.IsAllocated Then 定时文字原生缓冲句柄.Free()
            For Each pointer In 定时文字UTF8缓存.Values
                If pointer <> IntPtr.Zero Then Marshal.FreeCoTaskMem(pointer)
            Next
            定时文字UTF8缓存.Clear()
            定时文字原生缓冲 = Array.Empty(Of 原生定时文字命令)()
        End SyncLock
        释放取消源.Dispose()
        Dim 忽略 As 播放器事件参数 = Nothing
        While 待处理事件.TryDequeue(忽略)
        End While
        GC.SuppressFinalize(Me)
    End Sub

    Private Delegate Function 路径调用(原生句柄 As 播放器原生句柄, 路径UTF8 As IntPtr) As 原生播放器结果
    Private Delegate Function 文本调用(原生句柄 As 播放器原生句柄, 输出 As IntPtr, 输出大小 As UInteger, ByRef 所需大小 As UInteger) As 原生播放器结果

    Private Sub 调用路径(调用 As 路径调用, 值 As String)
        ArgumentException.ThrowIfNullOrWhiteSpace(值)
        Dim 指针 = Marshal.StringToCoTaskMemUTF8(值)
        Try
            检查结果(调用(取得句柄(), 指针))
        Finally
            Marshal.FreeCoTaskMem(指针)
        End Try
    End Sub

    ' I/O 2.0 打开：优先走 OpenEx，按本地/网络路径复现旧 Open / OpenNetwork 语义。
    ' 本地文件 flags=0（内核新默认即禁网，与旧 Open 不触网一致）；网络路径带
    ' AllowNetwork | AllowReconnect | AllowDegrade，等价旧 OpenNetwork 的重连/降级。
    ' 旧内核没有 OpenEx 导出时回退旧入口，行为保持不变。当前宿主无地址栏入口，
    ' 网络路径实际不会被触发；这里只把接线做对，不新增网络输入 UI。
    Private Sub 调用打开路径(值 As String)
        ArgumentException.ThrowIfNullOrWhiteSpace(值)
        Dim 指针 = Marshal.StringToCoTaskMemUTF8(值)
        Try
            Dim 是网络 = 媒体路径.是网络路径(值)
            Dim 标志 As UInteger
            If 是网络 Then
                标志 = 播放器原生接口.IO选项允许网络 Or 播放器原生接口.IO选项允许重连 Or
                       播放器原生接口.IO选项允许降级
            Else
                标志 = 0UI
            End If
            Dim 选项 As New 原生IO选项 With {
                .大小 = CUInt(Marshal.SizeOf(Of 原生IO选项)()),
                .版本 = 播放器原生接口.IO选项版本,
                .标志 = 标志,
                .空闲读取超时Ms = 0UI,
                .打开期限Ms = 0UI,
                .定位期限Ms = 0UI,
                .飞行最大字节数 = 0UL
            }
            If 播放器原生接口.支持打开扩展 Then
                检查结果(播放器原生接口.打开扩展(取得句柄(), 指针, 选项))
            ElseIf 是网络 Then
                检查结果(播放器原生接口.FFF3FP_OpenNetwork(取得句柄(), 指针))
            Else
                检查结果(播放器原生接口.FFF3FP_Open(取得句柄(), 指针))
            End If
        Finally
            Marshal.FreeCoTaskMem(指针)
        End Try
    End Sub

    Private Function 读取原生文本(调用 As 文本调用) As String
        Dim 所需 As UInteger
        Dim 首次 = 调用(取得句柄(), IntPtr.Zero, 0UI, 所需)
        If 首次 <> 原生播放器结果.缓冲区不足 AndAlso 首次 <> 原生播放器结果.成功 Then 检查结果(首次)
        If 所需 <= 1 Then Return String.Empty
        Dim 缓冲区 = Marshal.AllocHGlobal(CInt(所需))
        Try
            检查结果(调用(取得句柄(), 缓冲区, 所需, 所需))
            Return Marshal.PtrToStringUTF8(缓冲区)
        Finally
            Marshal.FreeHGlobal(缓冲区)
        End Try
    End Function

    Friend Function 取得句柄() As 播放器原生句柄
        ObjectDisposedException.ThrowIf(Volatile.Read(已释放) <> 0, Me)
        Return 句柄
    End Function

    Private Sub 检查结果(结果 As 原生播放器结果)
        If 结果 = 原生播放器结果.成功 Then Return
        Dim 消息 = $"3FP 操作失败（{CInt(结果)}）。"
        Try
            Dim 原生消息 = 读取原生文本(AddressOf 播放器原生接口.FFF3FP_GetLastError)
            If Not String.IsNullOrWhiteSpace(原生消息) Then 消息 = 原生消息
        Catch
        End Try
        Throw New 播放器异常(CInt(结果), 消息)
    End Sub

    Private Shared Sub 接收原生事件(上下文 As IntPtr, 事件类型 As UInteger, 详情UTF8 As IntPtr)
        Try
            Dim 状态 = TryCast(GCHandle.FromIntPtr(上下文).Target, 回调状态)
            Dim 目标 As 播放器会话 = Nothing
            If 状态?.目标 IsNot Nothing AndAlso 状态.目标.TryGetTarget(目标) Then
                目标.投递事件(New 播放器事件参数(CType(事件类型, 播放器事件类型), Marshal.PtrToStringUTF8(详情UTF8)))
            End If
        Catch
        End Try
    End Sub

    Private Sub 投递事件(参数 As 播放器事件参数)
        If Volatile.Read(已释放) <> 0 Then Return
        If 同步上下文 IsNot Nothing Then
            同步上下文.Post(Sub(state)
                                  If Volatile.Read(已释放) = 0 Then 引发事件(参数)
                              End Sub, Nothing)
            Return
        End If
        待处理事件.Enqueue(参数)
        If Interlocked.CompareExchange(事件排程中, 1, 0) = 0 Then
            ThreadPool.QueueUserWorkItem(Sub(state) 排空事件())
        End If
    End Sub

    Private Sub 排空事件()
        Do
            Dim 参数 As 播放器事件参数 = Nothing
            While Volatile.Read(已释放) = 0 AndAlso 待处理事件.TryDequeue(参数)
                Try
                    引发事件(参数)
                Catch
                End Try
            End While
            Interlocked.Exchange(事件排程中, 0)
            If 待处理事件.IsEmpty OrElse Interlocked.CompareExchange(事件排程中, 1, 0) <> 0 Then Exit Do
        Loop
    End Sub

    Private Sub 引发事件(参数 As 播放器事件参数)
        If 参数.类型 = 播放器事件类型.打开完成 Then
            SyncLock 色彩模块锁
                媒体绑定后重启色彩变换处理器()
            End SyncLock
        ElseIf 参数.类型 = 播放器事件类型.操作完成 AndAlso
               参数.详情JSON IsNot Nothing AndAlso
               参数.详情JSON.Contains("""operation"":""select-video""", StringComparison.Ordinal) Then
            SyncLock 色彩模块锁
                媒体绑定后重启色彩变换处理器()
            End SyncLock
        End If
        RaiseEvent 播放器事件(Me, 参数)
        Select Case 参数.类型
            Case 播放器事件类型.状态变化 : RaiseEvent 状态变化(Me, 参数)
            Case 播放器事件类型.打开完成 : RaiseEvent 打开完成(Me, 参数)
            Case 播放器事件类型.操作完成 : RaiseEvent 操作完成(Me, 参数)
            Case 播放器事件类型.播放结束 : RaiseEvent 播放结束(Me, 参数)
            Case 播放器事件类型.错误 : RaiseEvent 错误(Me, 参数)
            Case 播放器事件类型.色彩模式变化 : RaiseEvent 色彩模式变化(Me, 参数)
            Case 播放器事件类型.设备变化 : RaiseEvent 设备变化(Me, 参数)
            Case 播放器事件类型.首帧呈现 : RaiseEvent 首帧呈现(Me, 首帧呈现事件参数.解析(参数.详情JSON))
        End Select
    End Sub

    Private Shared Function 读取事件消息(JSON As String) As String
        Try
            Using 文档 = JsonDocument.Parse(JSON)
                Dim 值 As JsonElement
                If 文档.RootElement.TryGetProperty("message", 值) Then Return 值.GetString()
            End Using
        Catch
        End Try
        Return "打开媒体失败。"
    End Function
End Class
