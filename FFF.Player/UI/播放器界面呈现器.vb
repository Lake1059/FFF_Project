''' <summary>
''' 集中维护播放器控件的显示状态、进度条交互和文本自适应宽度。
''' 它不持有原生会话，所有播放操作通过事件交还给控制器。
''' </summary>
Friend NotInheritable Class 播放器界面呈现器
    Implements IDisposable

    Private Const 图片时间戳文本 As String = "图片"

    ' 与信息图层"双耳：HRTF 空间音频"那一行同色，同一件事在状态栏与信息层里
    ' 必须长得一样，否则用户会以为它们是两件事。
    Private Shared ReadOnly 双耳高亮色 As Color = Color.FromArgb(CByte(255), CByte(&H55), CByte(&HE7), CByte(&HEA))
    ' 直通是另一类输出（码流整轨交给端点），用告警橙与"双耳/多声道"区分开；
    ' 与切换到独占模式时的操作提示同色，用户一眼能连起来。
    Private Shared ReadOnly 直通高亮色 As Color = Color.FromArgb(CByte(255), CByte(&HFF), CByte(&HA8), CByte(&H5A))

    Private Enum 时间戳精度
        秒
        分钟
        小时
    End Enum

    Private ReadOnly 进度条 As LakeUI.ExcellentTrackBar
    Private ReadOnly 音量条 As LakeUI.ExcellentTrackBar
    Private ReadOnly 播放暂停按钮 As LakeUI.ModernButton
    Private ReadOnly 播放图标 As Image
    Private ReadOnly 暂停图标 As Image
    Private ReadOnly 解码按钮 As LakeUI.ModernButton
    Private ReadOnly HDR按钮 As LakeUI.ModernButton
    Private ReadOnly GainMap按钮 As LakeUI.ModernButton
    Private ReadOnly 视频编码按钮 As LakeUI.ModernButton
    Private ReadOnly 音频编码按钮 As LakeUI.ModernButton
    Private ReadOnly 声道数按钮 As LakeUI.ModernButton
    Private ReadOnly 双耳按钮 As LakeUI.ModernButton
    Private ReadOnly 时间标签 As LakeUI.HtmlColorLabel
    Private ReadOnly 状态栏 As LakeUI.ModernPanel
    Private ReadOnly HDR占位 As Control
    Private ReadOnly GainMap占位 As Control
    Private ReadOnly 视频编码占位 As Control
    Private ReadOnly 音频编码占位 As Control
    Private ReadOnly 声道数占位 As Control
    Private ReadOnly 双耳占位 As Control
    Private ReadOnly 画面控件 As 播放器画面控件
    Private ReadOnly 快照提供器 As Func(Of 播放器快照)
    Private ReadOnly 双耳状态提供器 As Func(Of 双耳状态)
    Private ReadOnly 正在切换提供器 As Func(Of Boolean)
    Private ReadOnly 解码器提供器 As Func(Of 解码模式)
    Private ReadOnly GainMap启用提供器 As Func(Of Boolean)
    Private ReadOnly 内容描述提供器 As Func(Of String)
    Private ReadOnly 刷新计时器 As LakeUI.PrecisionTimer

    Private 正在更新进度条 As Boolean
    Private 正在拖动进度条 As Boolean
    ' 已发出的异步跳转在快照收敛前保持目标位置，避免 100ms 刷新把滑条拉回旧播放点。
    Private 等待同步跳转毫秒 As Double = -1
    Private 等待同步跳转容差毫秒 As Double = 800
    Private 等待同步跳转截止Utc As DateTime = DateTime.MinValue
    Private 有媒体快照 As Boolean
    Private 已显示播放状态 As 播放状态 = 播放状态.空闲
    Private 当前媒体信息 As 媒体信息
    ' 音频输出徽章的文本要写"输出侧"，需要当前音频流的输出采样格式（WASAPI mix）。
        Private 当前音频流信息 As 媒体流信息
    Private 已显示视频流索引 As Integer = -1
    Private 已显示音频流索引 As Integer = -1
    Private 已释放 As Boolean
    Private 显示精确时间戳 As Boolean
    Private 滚轮余量 As Integer
    Private 未知时长已知上限毫秒 As Double

    ' 未知总时长时保留可拖动的初始量程；已读取范围超过它后继续扩展。
    Private Const 未知时长虚拟上限毫秒 As Double = 60000

    Private 上次时间戳测量文本 As String
    Private 图片模式已启用 As Boolean

    Friend Sub New(进度条 As LakeUI.ExcellentTrackBar,
                   音量条 As LakeUI.ExcellentTrackBar,
                   播放暂停按钮 As LakeUI.ModernButton,
                   播放图标 As Image,
                   暂停图标 As Image,
                   解码按钮 As LakeUI.ModernButton,
                   HDR按钮 As LakeUI.ModernButton,
                   GainMap按钮 As LakeUI.ModernButton,
                   视频编码按钮 As LakeUI.ModernButton,
                   音频编码按钮 As LakeUI.ModernButton,
                   声道数按钮 As LakeUI.ModernButton,
                   双耳按钮 As LakeUI.ModernButton,
                   时间标签 As LakeUI.HtmlColorLabel,
                   状态栏 As LakeUI.ModernPanel,
                   HDR占位 As Control,
                   GainMap占位 As Control,
                   视频编码占位 As Control,
                   音频编码占位 As Control,
                   声道数占位 As Control,
                   双耳占位 As Control,
                   画面控件 As 播放器画面控件,
                   快照提供器 As Func(Of 播放器快照),
                   双耳状态提供器 As Func(Of 双耳状态),
                   正在切换提供器 As Func(Of Boolean),
                   解码器提供器 As Func(Of 解码模式),
                   GainMap启用提供器 As Func(Of Boolean),
                   Optional 内容描述提供器 As Func(Of String) = Nothing)
        Me.进度条 = 进度条
        Me.音量条 = 音量条
        Me.播放暂停按钮 = 播放暂停按钮
        Me.播放图标 = 播放图标
        Me.暂停图标 = 暂停图标
        Me.解码按钮 = 解码按钮
        Me.HDR按钮 = HDR按钮
        Me.GainMap按钮 = GainMap按钮
        Me.视频编码按钮 = 视频编码按钮
        Me.音频编码按钮 = 音频编码按钮
        Me.声道数按钮 = 声道数按钮
        Me.双耳按钮 = 双耳按钮
        Me.时间标签 = 时间标签
        Me.状态栏 = 状态栏
        Me.HDR占位 = HDR占位
        Me.GainMap占位 = GainMap占位
        Me.视频编码占位 = 视频编码占位
        Me.音频编码占位 = 音频编码占位
        Me.声道数占位 = 声道数占位
        Me.双耳占位 = 双耳占位
        Me.画面控件 = 画面控件
        Me.快照提供器 = 快照提供器
        Me.双耳状态提供器 = 双耳状态提供器
        Me.正在切换提供器 = 正在切换提供器
        Me.解码器提供器 = 解码器提供器
        Me.GainMap启用提供器 = GainMap启用提供器
        Me.内容描述提供器 = 内容描述提供器
        刷新计时器 = New LakeUI.PrecisionTimer With {
            .Interval = 100,
            .DispatchMode = LakeUI.PrecisionTimer.DispatchModeEnum.NonBlocking,
            .OverrunPolicy = LakeUI.PrecisionTimer.OverrunPolicyEnum.Drop,
            .SynchronizingObject = 进度条
        }

        配置控件()
        时间标签.AutoSize = False
        ' 声道数徽章并入"音频输出"徽章（输出侧状态），旧控件只保留字段不显示。
        设置配对可见(声道数按钮, 声道数占位, False)
        AddHandler 进度条.MouseDown, AddressOf 进度条_MouseDown
        AddHandler 进度条.MouseUp, AddressOf 进度条_MouseUp
        AddHandler 进度条.ValueChanged, AddressOf 进度条_ValueChanged
        AddHandler 音量条.ValueChanged, AddressOf 音量条_ValueChanged
        AddHandler 时间标签.MouseDoubleClick, AddressOf 时间标签_MouseDoubleClick
        AddHandler 时间标签.MouseClick, AddressOf 时间标签_MouseClick
        AddHandler 画面控件.音量滚轮, AddressOf 画面控件_音量滚轮
        AddHandler 刷新计时器.Tick, AddressOf 刷新计时器_Tick

        更新全部自适应宽度()
        更新媒体信息(Nothing, Nothing)
        更新播放按钮(播放状态.空闲)
        更新解码按钮()
        ' 初始就要藏起来：否则状态栏上会先闪一个还没接上会话的 "HRTF"。
        刷新音频输出按钮()
        设置时间戳文本(TimeSpan.Zero, TimeSpan.Zero)
    End Sub

    Friend Event 请求跳转到关键帧 As EventHandler(Of 播放器跳转请求事件参数)
    Friend Event 请求跳转到位置 As EventHandler(Of 播放器跳转请求事件参数)
    Friend Event 音量已变更 As EventHandler(Of 播放器音量事件参数)
    Friend Event 播放状态已刷新 As EventHandler

    Friend ReadOnly Property 音量百分比 As Integer
        Get
            Return CInt(音量条.Value)
        End Get
    End Property

    ''' <summary>与播放/暂停按钮图标同步的当前状态，供任务栏缩略图按钮复用。</summary>
    Friend ReadOnly Property 当前播放状态 As 播放状态
        Get
            Return 已显示播放状态
        End Get
    End Property

    Friend Sub 设置音量百分比(百分比 As Integer)
        If 已释放 Then Return
        音量条.Value = Math.Clamp(百分比, 0, 100)
    End Sub

    Friend Sub 启动()
        If Not 已释放 Then 刷新计时器.Start()
    End Sub

    Friend Sub 刷新()
        If 已释放 Then Return
        更新解码按钮()
        ' 音频输出徽章挂在会话/快照上而不是媒体信息上：设备一换、直通一接管，
        ' 它就该变，不必等下一帧解码。会话缺席时提供器给"不可用"，徽章自己隐藏。
        刷新音频输出按钮()
        Dim 快照 = 快照提供器()
        If 快照 Is Nothing Then
            If 有媒体快照 Then 清除媒体()
            Return
        End If

        有媒体快照 = True
        ' 切流由原生工作线程异步完成，按实际快照刷新，不能在发出切流请求时提前更新。
        If 当前媒体信息 IsNot Nothing AndAlso
            (快照.当前视频流 <> 已显示视频流索引 OrElse 快照.当前音频流 <> 已显示音频流索引) Then
            更新媒体信息(当前媒体信息, 快照)
        End If
        更新播放按钮(快照.状态)
        ' 图片模式不计算时间轴，时间戳位置显示媒体类型。
        If 图片模式已启用 Then
            设置时间戳文本(TimeSpan.Zero, TimeSpan.Zero)
            刷新HDR按钮(快照)
            刷新GainMap按钮(快照)
            RaiseEvent 播放状态已刷新(Me, EventArgs.Empty)
            Return
        End If
        If Not 正在拖动进度条 Then
            Dim 允许同步快照位置 As Boolean = True
            If 等待同步跳转毫秒 >= 0 Then
                Dim 时间轴活跃 As Boolean = (快照.状态 = 播放状态.就绪 OrElse
                    快照.状态 = 播放状态.正在播放 OrElse 快照.状态 = 播放状态.已暂停)
                If 时间轴活跃 AndAlso DateTime.UtcNow < 等待同步跳转截止Utc AndAlso
                    Math.Abs(快照.播放位置.TotalMilliseconds - 等待同步跳转毫秒) > 等待同步跳转容差毫秒 Then
                    ' 异步跳转尚未被快照采纳：继续显示目标点，不回弹到跳转前的旧播放位置。
                    Dim 保持值 As Double = 等待同步跳转毫秒
                    If 进度条.Maximum > 0 Then 保持值 = Math.Clamp(保持值, 进度条.Minimum, 进度条.Maximum)
                    正在更新进度条 = True
                    Try
                        If 进度条.Value <> 保持值 Then 进度条.Value = 保持值
                    Finally
                        正在更新进度条 = False
                    End Try
                    设置时间戳文本(TimeSpan.FromMilliseconds(等待同步跳转毫秒),
                        If(快照.已知总时长, 快照.总时长, TimeSpan.Zero))
                    允许同步快照位置 = False
                Else
                    等待同步跳转毫秒 = -1
                End If
            End If
            If 允许同步快照位置 Then
                正在更新进度条 = True
                Try
                    If 快照.已知总时长 AndAlso 快照.总时长 > TimeSpan.Zero Then
                        未知时长已知上限毫秒 = 0
                        Dim 最大值 = 快照.总时长.TotalMilliseconds
                        If 进度条.Minimum <> 0 Then 进度条.Minimum = 0
                        If 进度条.Maximum <> 最大值 Then 进度条.Maximum = 最大值
                        Dim 新值 = Math.Clamp(快照.播放位置.TotalMilliseconds, 0, 最大值)
                        If 进度条.Value <> 新值 Then 进度条.Value = 新值
                    Else
                        Dim 当前位置 = Math.Max(0, 快照.播放位置.TotalMilliseconds)
                        未知时长已知上限毫秒 = Math.Max(未知时长已知上限毫秒, Math.Max(当前位置, 快照.已读取范围.TotalMilliseconds))
                        If 进度条.Minimum <> 0 Then 进度条.Minimum = 0
                        ' 未知时长模式以虚拟上限维持非退化量程（见 未知时长虚拟上限毫秒 注释），
                        ' 保证起步阶段点击不落 0；已探明范围超过虚拟上限后量程跟随增长。
                        Dim 量程上限 = Math.Max(未知时长已知上限毫秒, 未知时长虚拟上限毫秒)
                        If 进度条.Maximum <> 量程上限 Then
                            进度条.Maximum = 量程上限
                        End If
                        ' 显示值仍 clamp 在已见位置（未知时长已知上限毫秒）之内，不超前于实际播放范围。
                        Dim 新值 = Math.Min(当前位置, 未知时长已知上限毫秒)
                        If 进度条.Value <> 新值 Then 进度条.Value = 新值
                    End If
                Finally
                    正在更新进度条 = False
                End Try
                设置时间戳文本(快照.播放位置, If(快照.已知总时长, 快照.总时长, TimeSpan.Zero))
            End If
        End If
        刷新HDR按钮(快照)
        刷新GainMap按钮(快照)
        RaiseEvent 播放状态已刷新(Me, EventArgs.Empty)
    End Sub

    Friend Sub 更新媒体信息(信息 As 媒体信息, 快照 As 播放器快照)
        当前媒体信息 = 信息
        更新章节标记(信息)
        已显示视频流索引 = If(快照 Is Nothing, -1, 快照.当前视频流)
        已显示音频流索引 = If(快照 Is Nothing, -1, 快照.当前音频流)
        Dim 视频流 As 媒体流信息 = Nothing
        Dim 音频流 As 媒体流信息 = Nothing
        If 信息 IsNot Nothing Then
            视频流 = 信息.流.FirstOrDefault(Function(x) x.类型 = "video" AndAlso Not x.是封面图 AndAlso
                (快照 Is Nothing OrElse x.索引 = 快照.当前视频流))
            音频流 = 信息.流.FirstOrDefault(Function(x) x.类型 = "audio" AndAlso
                (快照 Is Nothing OrElse x.索引 = 快照.当前音频流))
        End If

        状态栏.SuspendLayout()
        Try
            设置配对可见(视频编码按钮, 视频编码占位, 视频流 IsNot Nothing)
            设置配对可见(音频编码按钮, 音频编码占位, 音频流 IsNot Nothing)
            当前音频流信息 = 音频流

            If 视频流 IsNot Nothing Then 设置自适应文本(视频编码按钮, 格式化视频编码(视频流.编码))
            If 音频流 IsNot Nothing Then
                设置自适应文本(音频编码按钮, 音频流.编码.ToUpperInvariant())
            End If
        Finally
            状态栏.ResumeLayout(True)
        End Try

        刷新HDR按钮(快照)
        刷新GainMap按钮(快照)
    End Sub

    Friend Sub 媒体已打开(保留当前范围 As Boolean)
        If Not 保留当前范围 Then 未知时长已知上限毫秒 = 0
    End Sub

    ''' <summary>静态图片模式下隐藏进度条，时间戳位置显示“图片”。</summary>
    Friend Sub 设置图片模式(启用 As Boolean)
        If 已释放 OrElse 图片模式已启用 = 启用 Then Return
        图片模式已启用 = 启用
        进度条.Visible = Not 启用
        设置时间戳文本(TimeSpan.Zero, TimeSpan.Zero)
        If Not 启用 Then 刷新()
    End Sub

    Friend Sub 清除媒体()
        等待同步跳转毫秒 = -1
        有媒体快照 = False
        图片模式已启用 = False
        进度条.Visible = True
        重置媒体进度条()
        设置时间戳文本(TimeSpan.Zero, TimeSpan.Zero)
        更新媒体信息(Nothing, Nothing)
        更新播放按钮(播放状态.空闲)
        RaiseEvent 播放状态已刷新(Me, EventArgs.Empty)
    End Sub

    Friend Sub 设置精确时间戳(启用 As Boolean)
        If 已释放 Then Return
        显示精确时间戳 = 启用
        Dim 快照 = 快照提供器()
        If 快照 Is Nothing Then
            设置时间戳文本(TimeSpan.Zero, TimeSpan.Zero)
        Else
            设置时间戳文本(快照.播放位置, If(快照.已知总时长, 快照.总时长, TimeSpan.Zero))
        End If
    End Sub

    Friend Sub 更新Dpi()
        更新全部自适应宽度()
    End Sub

    Friend Sub 更新字体()
        更新全部自适应宽度()
    End Sub

    Friend Sub 调整音量(增量 As Integer)
        音量条.Value = Math.Clamp(音量条.Value + 增量, 0, 100)
    End Sub

    Private Sub 配置控件()
        进度条.Minimum = 0
        进度条.Maximum = 0
        进度条.SmallChange = 1000
        进度条.LargeChange = 5000
        进度条.Value = 0
        音量条.Minimum = 0
        音量条.Maximum = 100
        音量条.SmallChange = 5
        音量条.LargeChange = 10
        音量条.Value = 100
    End Sub

    Private Sub 刷新计时器_Tick(sender As Object, e As EventArgs)
        刷新()
    End Sub

    Private Sub 进度条_MouseDown(sender As Object, e As MouseEventArgs)
        If e.Button <> MouseButtons.Left OrElse Not 进度条可调整() Then Return
        Dim scale As Single = CSng(进度条.DeviceDpi / 96.0)
        Dim width = 10.0F * scale
        Dim height = 8.0F * scale
        Dim distance = 2.0F * scale
        ' 章节标记命中按量程（Maximum-Minimum）比例换算；未知时长文件通常无章节标记，
        ' 循环自然跳过，无需为虚拟量程做特殊处理。
        For index = 进度条.ChapterMarkers.Count - 1 To 0 Step -1
            Dim marker = 进度条.ChapterMarkers(index)
            If Double.IsNaN(marker.Position) OrElse marker.Position < 进度条.Minimum OrElse marker.Position > 进度条.Maximum Then Continue For
            Dim x = CSng(进度条.Padding.Left + (marker.Position - 进度条.Minimum) / (进度条.Maximum - 进度条.Minimum) * (进度条.ClientSize.Width - 进度条.Padding.Horizontal))
            Dim rect As New RectangleF(x - width / 2.0F, distance, width, height)
            If Not rect.Contains(e.Location) Then Continue For
            正在拖动进度条 = False
            正在更新进度条 = True
            Try
                进度条.Value = marker.Position
            Finally
                正在更新进度条 = False
            End Try
            标记等待同步跳转(进度条.Value, 2000)
            RaiseEvent 请求跳转到关键帧(Me,
                New 播放器跳转请求事件参数(TimeSpan.FromMilliseconds(进度条.Value)))
            Return
        Next
        等待同步跳转毫秒 = -1
        正在拖动进度条 = True
    End Sub
    Private Sub 进度条_MouseUp(sender As Object, e As MouseEventArgs)
        If e.Button <> MouseButtons.Left OrElse Not 正在拖动进度条 Then Return
        正在拖动进度条 = False
        请求跳转()
    End Sub

    Private Sub 进度条_ValueChanged(sender As Object, e As EventArgs)
        If 正在更新进度条 OrElse Not 进度条可调整() Then Return
        Dim 快照 = 快照提供器()
        Dim 总时长 = If(快照 Is Nothing, TimeSpan.Zero, 快照.总时长)
        设置时间戳文本(TimeSpan.FromMilliseconds(进度条.Value), 总时长)
        If Not 正在拖动进度条 Then 请求跳转()
    End Sub

    Private Sub 时间标签_MouseDoubleClick(sender As Object, e As MouseEventArgs)
        If e.Button = MouseButtons.Left Then 复制时间戳(False)
    End Sub

    Private Sub 时间标签_MouseClick(sender As Object, e As MouseEventArgs)
        If e.Button = MouseButtons.Right Then 复制时间戳(True)
    End Sub

    Private Sub 复制时间戳(复制总时长 As Boolean)
        If 已释放 OrElse 图片模式已启用 OrElse Not 有媒体快照 OrElse 正在切换提供器() Then Return
        Dim 快照 = 快照提供器()
        If 快照 Is Nothing OrElse Not 播放器控制器.可操作(快照.状态) Then Return
        If 复制总时长 Then
            If Not 快照.已知总时长 OrElse 快照.总时长 <= TimeSpan.Zero Then Return
        ElseIf 快照.播放位置 < TimeSpan.Zero Then
            Return
        End If

        ' 复制标签实际显示的精度（包括剪辑模式的毫秒），不带颜色标记。
        Dim 时间文本 = System.Text.RegularExpressions.Regex.Replace(时间标签.Text, "<[^>]*>", String.Empty).Split("/"c)
        If 时间文本.Length <> 2 Then Return
        Dim 文本 = 时间文本(If(复制总时长, 1, 0)).Trim()
        If Not System.Text.RegularExpressions.Regex.IsMatch(文本, "^\d+(?::\d{2}){0,2}(?:\.\d{3})?$") Then Return
        Try
            Clipboard.SetText(文本)
        Catch ex As System.Runtime.InteropServices.ExternalException
            ' 剪贴板被占用时不显示成功提示。
            Return
        End Try
        LakeUI.ExFloatingTip(时间标签, If(复制总时长, "已复制总时间戳", "已复制当前时间戳"))
    End Sub

    Private Sub 音量条_ValueChanged(sender As Object, e As EventArgs)
        If 已释放 Then Return
        RaiseEvent 音量已变更(Me, New 播放器音量事件参数(CSng(音量条.Value / 100.0F)))
    End Sub

    Private Sub 画面控件_音量滚轮(sender As Object, e As MouseEventArgs)
        If 已释放 OrElse e.Delta = 0 OrElse
            (Control.ModifierKeys And Keys.Control) = Keys.Control Then Return
        滚轮余量 += e.Delta
        Dim 刻度 = 滚轮余量 \ 120
        If 刻度 = 0 Then Return
        滚轮余量 -= 刻度 * 120
        调整音量(刻度 * 5)
    End Sub

    Private Sub 标记等待同步跳转(目标毫秒 As Double, 容差毫秒 As Double)
        等待同步跳转毫秒 = 目标毫秒
        等待同步跳转容差毫秒 = 容差毫秒
        等待同步跳转截止Utc = DateTime.UtcNow.AddSeconds(3)
    End Sub

    Friend Sub 确认跳转落点(实际毫秒 As Double)
        ' 原生已完成并把落点写进快照：立即解除临时保持值，下一次刷新按
        ' 实际落点（精确目标或降级后的关键帧）收敛，不再等 3 秒超时回弹。
        等待同步跳转毫秒 = -1
    End Sub

    Private Sub 请求跳转()
        If Not 进度条可调整() Then Return
        Dim 目标毫秒 = 进度条.Value
        标记等待同步跳转(目标毫秒, 800)
        ' 核心按统一落点策略处理：多数播放态跳转直接落到前序关键帧，
        ' 许可条件下（缓存命中/参考帧解码路线/暂停态）精确落到目标帧。
        RaiseEvent 请求跳转到位置(Me,
            New 播放器跳转请求事件参数(TimeSpan.FromMilliseconds(目标毫秒)))
    End Sub

    Private Function 进度条可调整() As Boolean
        If 正在切换提供器() Then Return False
        Dim 快照 = 快照提供器()
        If 快照 Is Nothing Then Return False
        If Not 播放器控制器.可操作(快照.状态) Then Return False
        If 快照.已知总时长 AndAlso 快照.总时长 > TimeSpan.Zero Then
            ' 已知时长模式：保持原 Maximum>Minimum 量程门槛，行为不变（R2.2 回归不变式）。
            Return 进度条.Maximum > 进度条.Minimum
        End If
        ' 未知时长模式（R1.1/R1.2）：起步阶段 Maximum=Minimum=0，原量程门槛会拦下全部
        ' 点击，此处放宽为可点击，点击换算基准由刷新播放状态维护的虚拟上限量程保证不落 0。
        ' 静态图片/loop-aware 图像解容器的时长同样被有意置 0，必须维持进度条禁用（R1.5）。
        Return Not 图片模式已启用
    End Function

    Private Sub 更新播放按钮(状态 As 播放状态)
        已显示播放状态 = 状态
        Dim 图标 = If(状态 = 播放状态.正在播放, 暂停图标, 播放图标)
        If Not ReferenceEquals(播放暂停按钮.BackImage, 图标) Then 播放暂停按钮.BackImage = 图标
        If 播放暂停按钮.Text.Length > 0 Then 播放暂停按钮.Text = String.Empty
    End Sub

    Private Sub 重置媒体进度条()
        正在更新进度条 = True
        Try
            未知时长已知上限毫秒 = 0
            进度条.ClearChapterMarkers()
            进度条.Minimum = 0
            进度条.Maximum = 0
            进度条.Value = 0
        Finally
            正在更新进度条 = False
            正在拖动进度条 = False
        End Try
    End Sub

    Private Sub 更新章节标记(信息 As 媒体信息)
        进度条.ClearChapterMarkers()
        If 信息 Is Nothing OrElse 信息.章节 Is Nothing Then Return
        For Each 章节 In 信息.章节
            Dim 位置 = TimeSpan.FromTicks(章节.开始时间100纳秒).TotalMilliseconds
            If 位置 < 0 OrElse (信息.时长 > TimeSpan.Zero AndAlso 位置 > 信息.时长.TotalMilliseconds) Then Continue For
            Dim 标题 = If(String.IsNullOrWhiteSpace(章节.标题), "未命名章节", 章节.标题)
            进度条.AddChapterMarker(位置, 标题, LakeUI.ExcellentTrackBar.LabelSideEnum.TopOrLeft)
        Next
    End Sub
    Private Sub 更新解码按钮()
        设置自适应文本(解码按钮, If(解码器提供器() = 解码模式.GPU, "GPU", "CPU"))
    End Sub

    ''' <summary>音频输出徽章：把原来并排的"双耳"与"声道数"合成一个按钮。
    ''' 按钮文字显示**源内容规格**（当前音轨的源声道布局）；点击循环输出模式。
    ''' 直通/IAMF/HRTF 三个输出状态都以内核回读的"实际接管"为准
    ''' （音频直通已接管 / IAMF已接管 / 音频双耳渲染生效——床真的被外部渲染器拥有），
    ''' 输出侧状态与提示放在 ToolTip；设备热切换后由 Form1 经 更新音频流信息 重探。</summary>
    Private Sub 刷新音频输出按钮()
        Dim 状态 = 双耳状态提供器()
        Dim 快照 = 快照提供器()
        Dim 直通中 = 快照 IsNot Nothing AndAlso 快照.音频直通已接管
        Dim 双耳生效 = 快照 IsNot Nothing AndAlso 快照.音频双耳渲染生效
        Dim 可见 = 直通中 OrElse 双耳生效 OrElse 状态.可用 OrElse 当前音频流信息 IsNot Nothing
        设置配对可见(双耳按钮, 双耳占位, 可见)
        If Not 可见 Then Return

        ' 按钮正文固定显示源内容规格，不跟随目标输出模式变化。
        Dim 源文本 = 格式化源布局(当前音频流信息, 快照)
        Dim 输出文本 As String
        Dim 颜色 As Color
        If 直通中 Then
            输出文本 = "直通"
            颜色 = 直通高亮色
        ElseIf 快照 IsNot Nothing AndAlso 快照.IAMF已接管 Then
            ' IAMF 由外部渲染器接管声场，布局就是它渲染的目标（7.1.4 等）。
            输出文本 = 格式化IAMF布局(快照)
            颜色 = Color.Silver
        ElseIf 双耳生效 Then
            输出文本 = "HRTF"
            颜色 = 双耳高亮色
        Else
            输出文本 = 格式化输出布局(当前音频流信息)
            颜色 = Color.Silver
        End If
        设置自适应文本(双耳按钮, 源文本)
        If 双耳按钮.ForeColor <> 颜色 Then 双耳按钮.ForeColor = 颜色

        Dim 提示 = 输出徽章提示(输出文本, 状态, 快照, 直通中, 双耳生效)
        If Not String.Equals(双耳按钮.ToolTipText, 提示, StringComparison.Ordinal) Then
            双耳按钮.ToolTipText = 提示
        End If
    End Sub

    ''' <summary>源内容布局名：取当前音轨的源声道数，优先于任何输出侧 mix 声道数。</summary>
    Private Shared Function 格式化源布局(流 As 媒体流信息, 快照 As 播放器快照) As String
        If 快照 IsNot Nothing AndAlso 快照.IAMF已接管 Then
            Dim 内容声道 = 快照.IAMF内容声道数
            If 内容声道 > 0 Then Return 格式化声道数(内容声道)
            Dim 布局 = 快照.IAMF布局名
            If Not String.IsNullOrWhiteSpace(布局) Then Return 布局
            If 快照.IAMF声道数 > 0 Then Return 格式化声道数(快照.IAMF声道数)
        End If
        If 流 Is Nothing Then Return "音频"
        If 流.声道数 > 0 Then Return 格式化声道数(流.声道数)
        If Not String.IsNullOrWhiteSpace(流.声道布局) Then Return 流.声道布局.Trim()
        Return "音频"
    End Function

    ''' <summary>输出侧布局名：内核回报的输出声道数优先（WASAPI mix），缺席时退回源流。</summary>
    Private Shared Function 格式化输出布局(流 As 媒体流信息) As String
        If 流 Is Nothing Then Return "音频"
        Dim 声道 = If(流.输出声道数 > 0, 流.输出声道数, 流.声道数)
        Return 格式化声道数(声道)
    End Function

    Private Shared Function 格式化IAMF布局(快照 As 播放器快照) As String
        Dim 布局 = 快照.IAMF布局名
        If Not String.IsNullOrWhiteSpace(布局) Then Return 布局
        Return 格式化声道数(快照.IAMF声道数)
    End Function

    Private Function 输出徽章提示(文本 As String, 状态 As 双耳状态, 快照 As 播放器快照,
                                  直通中 As Boolean, 双耳生效 As Boolean) As String
        If 直通中 Then Return "输出：源码直通（点击退出直通）"
        Dim 源 = String.Empty
        If 当前音频流信息 IsNot Nothing AndAlso 当前音频流信息.声道数 > 0 Then
            源 = " · 源 " & 格式化声道数(当前音频流信息.声道数)
        End If
        If 快照 IsNot Nothing AndAlso 快照.IAMF已接管 Then
            Return $"输出：IAMF {文本}（点击循环：传统/HRTF/直通）"
        End If
        If 双耳生效 Then
            Return "输出：HRTF 双耳空间音频（点击切换到其它输出）" & 源
        End If
        If 状态.可用 AndAlso 状态.期望双耳 AndAlso 当前音频流信息 IsNot Nothing AndAlso
            当前音频流信息.声道数 = 2 Then
            ' 双耳路由已就绪（耳机+自动/强制），但 2.0 没有床可交给渲染器——
            ' 直说"输出就是立体声"，不假绿。
            Return "输出：立体声（耳机双耳已就绪；当前音轨 2.0，无床可渲染）" & 源
        End If
        If Not 状态.可用 Then
            ' 可用=False 有两个真实原因，tooltip 必须分开说，不能都赖端点：
            '  a) 多声道端点（HRTF 只对 2 声道端点有意义）；
            '  b) 床渲染插槽未装——HRTF 的渲染实现由授权模块经函数表提供（本体只有
            '     接缝+折叠，见 FFF.Player.AudioRenderPlug.h 头注），模块缺席/未解锁
            '     时本体按设计静默回退折叠。按"缺席静默"纪律，措辞不提模块与授权。
            If 当前音频流信息 IsNot Nothing AndAlso 当前音频流信息.输出声道数 > 2 Then
                Return $"输出：{文本}（多声道输出，HRTF 不适用；点击循环 传统/直通）" & 源
            End If
            Return $"输出：{文本}（HRTF 渲染器未就绪；点击循环 传统/直通）" & 源
        End If
        Return $"输出：{文本}（点击循环：传统/HRTF/直通）" & 源
    End Function

    ''' <summary>设备热切换/WASAPI 模式变化后的轻量重探：只换音频流的输出采样信息
    ''' 并立即刷新徽章，不动章节标记与编码徽章（完整更新走 更新媒体信息）。</summary>
    Friend Sub 更新音频流信息(信息 As 媒体信息)
        If 已释放 Then Return
        Dim 快照 = 快照提供器()
        If 信息 Is Nothing Then
            当前音频流信息 = Nothing
        Else
            当前音频流信息 = 信息.流.FirstOrDefault(Function(x) x.类型 = "audio" AndAlso
                (快照 Is Nothing OrElse x.索引 = 快照.当前音频流))
        End If
        刷新音频输出按钮()
    End Sub

    ''' <summary>点击循环用：当前音轨的源声道数（决定 HRTF 有没有床可渲染）。</summary>
    Friend ReadOnly Property 当前音频声道数 As Integer
        Get
            Return If(当前音频流信息?.声道数, 0)
        End Get
    End Property

    Private Sub 刷新HDR按钮(快照 As 播放器快照)
        ' P5 没有标准 HDR VUI，内核快照的 是HDR源=0；模块已识别为 P5 时仍须提供 HDR 档位按钮。
        Dim 内容 = If(内容描述提供器 Is Nothing, String.Empty, 内容描述提供器())
        Dim 可见 = 快照 IsNot Nothing AndAlso
            播放器信息图层呈现器.视为HDR源(快照.是HDR源, 内容)
        设置配对可见(HDR按钮, HDR占位, 可见)
        If Not 可见 Then Return

        ' 徽章描述"现在看到的是什么"：优先用实际色彩模式。SDR 屏上请求真实HDR
        ' 会被内核降级成映射SDR，此时显示请求值会写出与实际不符的 "HDR"。
        Select Case 快照.实际色彩模式
            Case 色彩输出模式.映射到SDR
                设置自适应文本(HDR按钮, "SDR")
            Case 色彩输出模式.原始HDR按SDR呈现
                设置自适应文本(HDR按钮, "原始")
            Case 色彩输出模式.峰值映射HDR
                设置自适应文本(HDR按钮, "HDR")
        End Select
    End Sub

    Private Sub 刷新GainMap按钮(快照 As 播放器快照)
        ' 判可见只用"静态图片 + gainmap.applyOk && baseAvailable"，**绝不**用 是HDR源——
        ' GainMap 也可能出现在 SDR 源上。视频、普通无增益图、以及 decoded_not_applied /
        ' fail_closed_*（未真施加或没有可回退底图）一律不显示按钮。
        Dim 信息 = 当前媒体信息
        Dim gainMap = 信息?.GainMap
        Dim 可见 = 快照 IsNot Nothing AndAlso 信息 IsNot Nothing AndAlso
            信息.是静态图片 AndAlso gainMap IsNot Nothing AndAlso gainMap.可用
        设置配对可见(GainMap按钮, GainMap占位, 可见)
        If Not 可见 Then Return

        ' 文本以原生实际开关（控制器镜像，仅在原生 setter 成功后才提交）为准：
        ' 启用 = 看到的是 GainMap 施加缓冲；关闭 = 看到的是原始底图。
        Dim 启用 = GainMap启用提供器 IsNot Nothing AndAlso GainMap启用提供器()
        设置自适应文本(GainMap按钮, If(启用, "GainMap", "原始"))
    End Sub

    Private Sub 更新全部自适应宽度()
        For Each 按钮 In {解码按钮, HDR按钮, GainMap按钮, 视频编码按钮, 音频编码按钮, 双耳按钮}
            更新自适应宽度(按钮)
        Next
        更新时间戳自适应宽度(创建时间戳测量文本(时间标签.Text), True)
    End Sub

    Private Sub 设置自适应文本(控件 As Control, 文本 As String)
        Dim 显示文本 = If(String.IsNullOrWhiteSpace(文本), "?", 文本)
        If 控件.Text = 显示文本 Then Return
        控件.Text = 显示文本
        更新自适应宽度(控件)
    End Sub

    Private Shared Sub 设置配对可见(按钮 As Control, 占位 As Control, 可见 As Boolean)
        按钮.Visible = 可见
        占位.Visible = 可见
    End Sub

    Private Shared Sub 更新自适应宽度(控件 As Control)
        If TypeOf 控件 Is LakeUI.HtmlColorLabel Then
            Dim 标签 = DirectCast(控件, LakeUI.HtmlColorLabel)
            控件.Width = Math.Max(1, 标签.GetPreferredSize(Size.Empty).Width)
            Return
        End If

        Dim 缩放 = CSng(控件.DeviceDpi / 96.0F)
        Dim 文本宽度 = LakeUI.D3D_TextInterop.MeasureWidth(控件.Text, 控件.Font, 缩放)
        Dim 绘制保留宽度 As Integer
        If TypeOf 控件 Is LakeUI.ModernButton Then
            Dim 按钮 = DirectCast(控件, LakeUI.ModernButton)
            绘制保留宽度 = CInt(Math.Ceiling((按钮.BorderRadius * 2.0F + 按钮.BorderSize) * 缩放))
        End If
        控件.Width = Math.Max(1, 文本宽度 + 控件.Padding.Left + 控件.Padding.Right + 绘制保留宽度)
    End Sub

    Private Sub 更新时间戳自适应宽度(测量文本 As String, Optional 强制 As Boolean = False)
        ' 字体、DPI 或定时刷新也必须按当前模式测量，不能沿用时间字符占位。
        If 图片模式已启用 Then 测量文本 = 图片时间戳文本
        If Not 强制 AndAlso String.Equals(上次时间戳测量文本, 测量文本, StringComparison.Ordinal) Then Return
        ' GetPreferredSizeForText 返回设备像素；LakeUI 控件的 Width 是逻辑像素，
        ' 直接写入会在高 DPI/缩放环境下再乘一次倍率，导致时间戳两侧多出大片空白。
        时间标签.DeviceLayout.Width = Math.Max(1, 时间标签.GetPreferredSizeForText(测量文本, Size.Empty).Width)
        上次时间戳测量文本 = 测量文本
    End Sub

    Private Shared Function 格式化声道数(声道数 As Integer) As String
        Select Case 声道数
            Case 1 : Return "单声道"
            Case 2 : Return "立体声"
            Case 6 : Return "5.1"
            Case 8 : Return "7.1"
            Case 10 : Return "5.1.4"
            Case 12 : Return "7.1.4"
            Case Else : Return $"{声道数}ch"
        End Select
    End Function

    Private Shared Function 格式化视频编码(编码 As String) As String
        Select Case If(编码, String.Empty).Trim().ToLowerInvariant()
            Case "h264", "avc", "avc1"
                Return "AVC"
            Case Else
                Return If(String.IsNullOrWhiteSpace(编码), String.Empty, 编码.Trim().ToUpperInvariant())
        End Select
    End Function

    Private Sub 设置时间戳文本(当前位置 As TimeSpan, 总时长 As TimeSpan)
        If 图片模式已启用 Then
            If 时间标签.Text <> 图片时间戳文本 Then 时间标签.Text = 图片时间戳文本
            更新时间戳自适应宽度(图片时间戳文本)
            Return
        End If
        Dim 精度 = 取得时间戳精度(当前位置, 总时长)
        Dim 总时长文本 = If(总时长 > TimeSpan.Zero OrElse Not 有媒体快照,
            格式化彩色时长(总时长, 精度), 格式化未知时长(精度))
        Dim HTML = $"{格式化彩色时长(当前位置, 精度, 显示精确时间戳)}<font color=""#AAB0B9""> / </font>{总时长文本}"
        If 时间标签.Text <> HTML Then 时间标签.Text = HTML
        更新时间戳自适应宽度(创建时间戳测量文本(HTML))
    End Sub

    Private Shared Function 创建时间戳测量文本(HTML As String) As String
        If String.IsNullOrEmpty(HTML) Then Return If(HTML, String.Empty)
        Dim 字符 = HTML.ToCharArray()
        Dim 在标签内 As Boolean
        For 索引 As Integer = 0 To 字符.Length - 1
            Select Case 字符(索引)
                Case "<"c
                    在标签内 = True
                Case ">"c
                    在标签内 = False
                Case Else
                    If Not 在标签内 AndAlso 字符(索引) >= "0"c AndAlso 字符(索引) <= "9"c Then
                        字符(索引) = "0"c
                    End If
            End Select
        Next
        Return New String(字符)
    End Function

    Private Shared Function 格式化未知时长(精度 As 时间戳精度) As String
        Const 未知颜色 = "#AAB0B9"
        Select Case 精度
            Case 时间戳精度.小时
                Return $"<font color=""{未知颜色}"">--:--:--</font>"
            Case 时间戳精度.分钟
                Return $"<font color=""{未知颜色}"">--:--</font>"
            Case Else
                Return $"<font color=""{未知颜色}"">--</font>"
        End Select
    End Function

    Private Shared Function 取得时间戳精度(当前位置 As TimeSpan, 总时长 As TimeSpan) As 时间戳精度
        Dim 最大时长 = If(当前位置 >= 总时长, 当前位置, 总时长)
        If 最大时长 >= TimeSpan.FromHours(1) Then Return 时间戳精度.小时
        If 最大时长 >= TimeSpan.FromMinutes(1) Then Return 时间戳精度.分钟
        Return 时间戳精度.秒
    End Function

    Private Shared Function 格式化彩色时长(时长 As TimeSpan, 精度 As 时间戳精度,
                                             Optional 显示毫秒 As Boolean = False) As String
        If 时长 < TimeSpan.Zero Then 时长 = TimeSpan.Zero
        Dim 小时 = CLng(Math.Floor(时长.TotalHours))
        Dim 分钟 = 时长.Minutes
        Dim 秒 = 时长.Seconds
        Const 小时颜色 = "#C3A2E4"
        Const 分钟颜色 = "#87B7ED"
        Const 秒颜色 = "#83BF9B"
        Const 冒号颜色 = "#E0A667"
        Const 小数颜色 = "#D2C084"
        Dim 小数 = If(显示毫秒,
            $"<font color=""{冒号颜色}"">.</font><font color=""{小数颜色}"">{时长.Milliseconds:000}</font>",
            String.Empty)
        Select Case 精度
            Case 时间戳精度.小时
                Return $"<font color=""{小时颜色}"">{小时:00}</font><font color=""{冒号颜色}"">:</font><font color=""{分钟颜色}"">{分钟:00}</font><font color=""{冒号颜色}"">:</font><font color=""{秒颜色}"">{秒:00}</font>{小数}"
            Case 时间戳精度.分钟
                Return $"<font color=""{分钟颜色}"">{分钟:00}</font><font color=""{冒号颜色}"">:</font><font color=""{秒颜色}"">{秒:00}</font>{小数}"
            Case Else
                Return $"<font color=""{秒颜色}"">{秒:00}</font>{小数}"
        End Select
    End Function

    Public Sub 释放() Implements IDisposable.Dispose
        If 已释放 Then Return
        已释放 = True
        刷新计时器.Stop()
        RemoveHandler 进度条.MouseDown, AddressOf 进度条_MouseDown
        RemoveHandler 进度条.MouseUp, AddressOf 进度条_MouseUp
        RemoveHandler 进度条.ValueChanged, AddressOf 进度条_ValueChanged
        RemoveHandler 音量条.ValueChanged, AddressOf 音量条_ValueChanged
        RemoveHandler 时间标签.MouseDoubleClick, AddressOf 时间标签_MouseDoubleClick
        RemoveHandler 时间标签.MouseClick, AddressOf 时间标签_MouseClick
        RemoveHandler 画面控件.音量滚轮, AddressOf 画面控件_音量滚轮
        RemoveHandler 刷新计时器.Tick, AddressOf 刷新计时器_Tick
        刷新计时器.Dispose()
    End Sub
End Class

Friend NotInheritable Class 播放器跳转请求事件参数
    Inherits EventArgs

    Friend Sub New(位置 As TimeSpan)
        Me.位置 = 位置
    End Sub

    Friend ReadOnly Property 位置 As TimeSpan
End Class

Friend NotInheritable Class 播放器音量事件参数
    Inherits EventArgs

    Friend Sub New(音量 As Single)
        Me.音量 = 音量
    End Sub

    Friend ReadOnly Property 音量 As Single
End Class
