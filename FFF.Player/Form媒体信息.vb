Imports LakeUI

''' <summary>播放器的实时诊断与完整媒体元数据视图。</summary>
Public Class Form媒体信息
    Private ReadOnly 获取媒体 As Func(Of 媒体信息)
    Private ReadOnly 获取快照 As Func(Of 播放器快照)
    Private ReadOnly 获取WASAPI模式 As Func(Of WASAPI共享模式)
    Private ReadOnly 获取输出尺寸 As Func(Of Size)
    Private ReadOnly 获取音频峰值 As Func(Of Single())
    Private ReadOnly 获取输入音频峰值 As Func(Of Single())
    Private ReadOnly 获取诊断记录 As Func(Of String)
    Private ReadOnly 获取媒体路径 As Func(Of String)
    Private ReadOnly 响度条 As LakeUI.ExcellentProgressBar()
    Private ReadOnly 输入响度条 As LakeUI.ExcellentProgressBar()
    Private ReadOnly 刷新定时器 As New LakeUI.PrecisionTimer With {.Interval = 200, .SynchronizingObject = Me}
    Private ReadOnly 响度刷新定时器 As New LakeUI.PrecisionTimer With {.Interval = 67, .SynchronizingObject = Me}
    Private ReadOnly 帧率刷新定时器 As New LakeUI.PrecisionTimer With {.Interval = 1000, .SynchronizingObject = Me}
    Private 上次视频帧次数 As ULong
    Private 上次采样时钟 As Long
    Private 最近实际帧率 As Double
    Private 元数据签名 As String = String.Empty
    Private 布局校准已排队 As Boolean
    ' 动态元数据在媒体信息页的“开流取一次”粘滞：逐帧值直接进签名会让 200ms
    ' 刷新反复重建列表并清掉选中项。换片/换流/换档后重置，取到首个有效读数冻结。
    Private 动态亮度键 As String = String.Empty
    Private 动态亮度已取 As Boolean
    Private 动态亮度版本 As Integer = -1
    Private 动态亮度窗口数 As Integer
    Private 动态亮度目标尼特 As Integer
    Private 动态亮度峰值尼特 As Integer
    Private 动态亮度特性 As UInteger
    Private 动态亮度曲线峰值尼特 As Integer

    Public Sub New(Optional mediaProvider As Func(Of 媒体信息) = Nothing,
                   Optional snapshotProvider As Func(Of 播放器快照) = Nothing,
                   Optional subtitleStatusProvider As Func(Of 定时文字状态) = Nothing,
                   Optional danmakuStatusProvider As Func(Of 定时文字状态) = Nothing,
                   Optional subtitleProvider As Func(Of 外部字幕轨道) = Nothing,
                   Optional danmakuProvider As Func(Of 弹幕资料库) = Nothing,
                   Optional wasapiProvider As Func(Of WASAPI共享模式) = Nothing,
                   Optional outputSizeProvider As Func(Of Size) = Nothing,
                   Optional audioPeakProvider As Func(Of Single()) = Nothing,
                   Optional inputAudioPeakProvider As Func(Of Single()) = Nothing,
                   Optional diagnosticNoticeProvider As Func(Of String) = Nothing,
                   Optional mediaPathProvider As Func(Of String) = Nothing)
        InitializeComponent()
        响度条 = {输出EPB_L, 输出EPB_R, 输出EPB_C, 输出EPB_LFE, 输出EPB_SL, 输出EPB_SR, 输出EPB_BL, 输出EPB_BR}
        输入响度条 = {输入EPB_L, 输入EPB_R, 输入EPB_C, 输入EPB_LFE, 输入EPB_SL, EPB_SR输入, 输入EPB_BL, 输入EPB_BR}
        获取媒体 = mediaProvider : 获取快照 = snapshotProvider
        获取WASAPI模式 = wasapiProvider : 获取输出尺寸 = outputSizeProvider
        获取音频峰值 = audioPeakProvider
        获取输入音频峰值 = inputAudioPeakProvider
        获取诊断记录 = diagnosticNoticeProvider
        获取媒体路径 = mediaPathProvider
    End Sub

    Private Sub Form媒体信息_Load(sender As Object, e As EventArgs) Handles MyBase.Load
        Form1.ThisIsYourWindow1.Attach(Me)
        字体控制.设置控件字体(设置.实例对象.字体, Me, Nothing, True)
        If UltraDetailListView1.Columns.Count > 0 Then UltraDetailListView1.Columns(0).Text = "媒体参数"
        校准宽度() : 调整响度计布局() : 重置响度条() : 刷新()
        ' 在启动一秒定时器前先建立基线，这样首个 Tick 就能给出完整的一秒统计值。
        更新实际帧率(安全获取(获取快照))
        AddHandler 刷新定时器.Tick, AddressOf 刷新定时器_Tick
        AddHandler 响度刷新定时器.Tick, AddressOf 响度刷新定时器_Tick
        AddHandler 帧率刷新定时器.Tick, AddressOf 帧率刷新定时器_Tick
        AddHandler LakeUI.GlobalOptions.UIScaleChanged, AddressOf UI倍率变化
        刷新定时器.Start()
        响度刷新定时器.Start()
        帧率刷新定时器.Start()
    End Sub

    Private Sub Form媒体信息_FormClosed(sender As Object, e As FormClosedEventArgs) Handles MyBase.FormClosed
        刷新定时器.Stop() : 刷新定时器.Dispose()
        响度刷新定时器.Stop() : 响度刷新定时器.Dispose()
        帧率刷新定时器.Stop() : 帧率刷新定时器.Dispose()
        RemoveHandler LakeUI.GlobalOptions.UIScaleChanged, AddressOf UI倍率变化
    End Sub

    Private Sub Form媒体信息_SizeChanged(sender As Object, e As EventArgs) Handles MyBase.SizeChanged
        请求宽度校准()
        调整响度计布局()
    End Sub

    Private Sub Form媒体信息_DpiChanged(sender As Object, e As DpiChangedEventArgs) Handles MyBase.DpiChanged
        ' WinForms applies the new DPI scale after this notification. Defer until
        ' the child layout has settled so we measure the final device-pixel sizes.
        请求宽度校准()
    End Sub

    Private Sub UI倍率变化(sender As Object, e As EventArgs)
        请求宽度校准()
    End Sub

    Private Sub 宽度容器尺寸变化(sender As Object, e As EventArgs) Handles Panel1.SizeChanged,
            Panel2.SizeChanged, UltraDetailListView1.SizeChanged
        请求宽度校准()
    End Sub

    Private Sub 请求宽度校准()
        If IsDisposed OrElse Not IsHandleCreated OrElse 布局校准已排队 Then Return
        布局校准已排队 = True
        Try
            BeginInvoke(Sub()
                            布局校准已排队 = False
                            If IsDisposed Then Return
                            校准宽度()
                        End Sub)
        Catch ex As InvalidOperationException
            布局校准已排队 = False
        End Try
    End Sub

    Private Sub 校准宽度()
        调整左栏宽度()
        调整列表列宽()
    End Sub

    Private Sub 刷新定时器_Tick(sender As Object, e As EventArgs)
        刷新()
    End Sub

    Private Sub 响度刷新定时器_Tick(sender As Object, e As EventArgs)
        刷新响度条()
    End Sub

    Private Sub 帧率刷新定时器_Tick(sender As Object, e As EventArgs)
        更新实际帧率(安全获取(获取快照))
    End Sub

    Public Sub 刷新()
        Dim 信息 = 安全获取(获取媒体)
        Dim 快照 = 安全获取(获取快照)
        刷新概要(信息, 快照)
        刷新列表(信息, 快照)
    End Sub

    Private Sub 刷新概要(信息 As 媒体信息, 快照 As 播放器快照)
        Dim 视频 = 查找流(信息, 快照, "video"), 音频 = 查找流(信息, 快照, "audio")
        Dim 输出 = 安全获取(获取输出尺寸)
        Dim 解码 = If(快照 Is Nothing, "—", If(快照.解码器 = 解码模式.GPU, "DXVA (D3D11VA)", "CPU"))
        If 视频 IsNot Nothing AndAlso Not String.IsNullOrWhiteSpace(视频.硬件加速) Then 解码 = 视频.硬件加速
        HCL_视频解码器.Text = 标签("视频解码器", If(视频 Is Nothing, "—", $"{视频.编码.ToUpperInvariant()} | {解码}"), "#C6D8FF")
        HCL_视频输入格式.Text = 标签("输入格式", If(视频 Is Nothing, "—", 视频输入格式(视频)), "#B7D7F0")
        HCL_视频输出格式.Text = 标签("输出格式", If(视频 Is Nothing, "—", 视频输出格式(视频, 快照)), "#9ED7C5")
        HCL_视频输入分辨率和实际渲染.Text = 标签("分辨率", If(视频 Is Nothing, "—", $"输入 {分辨率(视频.宽度, 视频.高度)} → 渲染 {尺寸(输出)}"), "#F0D8A8")
        HCL_视频输入帧率和实际渲染.Text = 标签("帧率", If(视频 Is Nothing, "—", $"输入 {帧率(视频.平均帧率)} → 实际 {最近实际帧率:F2} fps"), "#B7D7F0")
        HCL_视频实时比特率.Text = 标签("视频实时比特率", 比特率(If(快照 Is Nothing, 0UL, 快照.视频实时比特率)), "#CDB6EA")
        Dim 模式 = If(获取WASAPI模式 Is Nothing, WASAPI共享模式.共享, 安全获取(获取WASAPI模式))
        ' 直通接管时红标模式（独占非 PCM 载波本身就是"特殊状态"）：编码列换成模块
        ' 显示名承载不进标签，用"独占直通"点名路由；颜色沿用独占行的告警色。
        Dim 音频标签颜色 = If(模式 = WASAPI共享模式.独占, "IndianRed", "#9ED7C5")
        Dim 模式文本 = 模式.ToString()
        If 快照 IsNot Nothing AndAlso 快照.音频直通已接管 Then
            模式文本 = $"独占直通 ({快照.音频直通编解码})"
            音频标签颜色 = "IndianRed"
        End If
        HCL_音频编码.Text = 标签("音频 WASAPI", If(音频 Is Nothing, $"— · {模式文本}", $"{音频.编码.ToUpperInvariant()} | {模式文本}"), 音频标签颜色)
        HCL_音频输入格式.Text = 标签("输入格式", If(音频 Is Nothing, "—", 音频输入格式(音频)), "#B7D7F0")
        HCL_音频输出格式.Text = 标签("输出格式", If(音频 Is Nothing, "—", 音频输出格式(音频)), "#9ED7C5")
        HCL_音频实时比特率.Text = 标签("音频实时比特率", 比特率(If(快照 Is Nothing, 0UL, 快照.音频实时比特率)), "#CDB6EA")
    End Sub

    Private Sub 重置响度条()
        For Each bar In 响度条
            bar.Minimum = -60 : bar.Maximum = 0 : bar.Value = -60
        Next
    End Sub

    Private Sub 刷新响度条()
        Dim peaks = 安全获取(获取音频峰值)
        Dim inputPeaks = 安全获取(获取输入音频峰值)
        For i = 0 To 响度条.Length - 1
            Dim peak = If(peaks IsNot Nothing AndAlso i < peaks.Length, peaks(i), 0.0F)
            响度条(i).Value = CInt(Math.Clamp(20.0 * Math.Log10(Math.Clamp(peak, 0.000001F, 1.0F)), -60.0, 0.0))
            peak = If(inputPeaks IsNot Nothing AndAlso i < inputPeaks.Length, inputPeaks(i), 0.0F)
            输入响度条(i).Value = CInt(Math.Clamp(20.0 * Math.Log10(Math.Clamp(peak, 0.000001F, 1.0F)), -60.0, 0.0))
        Next
    End Sub

    Private Sub 调整响度计布局()
        If ModernPanel3 Is Nothing OrElse 输入音频响度计 Is Nothing OrElse 输出音频响度计 Is Nothing Then Return
        ModernPanel3.PerformLayout()
        输入音频响度计.Height = Math.Max(1, (输入音频响度计.Height + 输出音频响度计.Height) \ 2)
        ModernPanel3.PerformLayout()
    End Sub

    Private Sub 刷新列表(信息 As 媒体信息, 快照 As 播放器快照)
        Dim 媒体路径 = If(获取媒体路径 Is Nothing, String.Empty, If(安全获取(获取媒体路径), String.Empty))
        Dim 动态键 = If(信息 Is Nothing OrElse 快照 Is Nothing, String.Empty,
            $"{媒体路径}|{信息.文件大小}|{信息.时长100纳秒}|{快照.当前视频流}|{快照.当前音频流}|{快照.实际色彩模式}")
        If 动态键 <> 动态亮度键 Then
            动态亮度键 = 动态键
            动态亮度已取 = False
            动态亮度版本 = -1
            动态亮度窗口数 = 0
            动态亮度目标尼特 = 0
            动态亮度峰值尼特 = 0
            动态亮度特性 = 0UI
            动态亮度曲线峰值尼特 = 0
        End If
        If 快照 Is Nothing OrElse Not 快照.动态HDR元数据有效 Then
            ' 动态 HDR 保持超时/回退静态后，流级快照会变回无效；此时必须清掉
            ' 之前锁存的版本、范围和映射特性，不能继续显示“动态映射生效”。
            If 动态亮度已取 OrElse 动态亮度特性 <> 0UI OrElse 动态亮度曲线峰值尼特 <> 0 Then
                动态亮度已取 = False
                动态亮度版本 = -1
                动态亮度窗口数 = 0
                动态亮度目标尼特 = 0
                动态亮度峰值尼特 = 0
                动态亮度特性 = 0UI
                动态亮度曲线峰值尼特 = 0
            End If
        Else
            If Not 动态亮度已取 Then
                Dim 版本 = 快照.动态HDR元数据应用版本
                If (版本 >= 0 AndAlso 版本 < 255) OrElse 快照.动态HDR元数据窗口数 > 0 OrElse
                   快照.动态HDR元数据目标尼特 > 0 OrElse 快照.源峰值尼特 > 0 Then
                    动态亮度已取 = True
                    If 版本 >= 0 AndAlso 版本 < 255 Then 动态亮度版本 = 版本
                    动态亮度窗口数 = 快照.动态HDR元数据窗口数
                    动态亮度目标尼特 = 快照.动态HDR元数据目标尼特
                    动态亮度峰值尼特 = CInt(快照.源峰值尼特)
                End If
            End If
            ' 片内映射特性位在首帧着色器参数上传后才非零，可能晚于上面的首帧元数据锁存，
            ' 因此单独按「非零即更新」锁存，避免被永久锁成 0；动态失效时由上方整块清除。
            If 快照.动态色调映射特性 <> 0 Then
                动态亮度特性 = 快照.动态色调映射特性
                动态亮度曲线峰值尼特 = 快照.动态窗口目标曲线峰值尼特
            End If
        End If
        ' 签名只收“换片/换流/用户动作”才会变的东西。HDR规格、HDR处理路径、
        ' 动态HDR元数据有效是内核逐帧口径（无 SEI 的帧会被判回流级状态），
        ' 进签名会让列表每个 200ms 周期整体重建、选中项反复被清——正是那个
        ' “选上立马被取消”的缺陷。流级 HDR 口径已由流条目自身携带（x.HDR格式 /
        ' x.HDR处理说明 / x.动态HDR元数据），它们的任何变化仍在签名里。
        Dim HDR签名 = If(快照 Is Nothing, String.Empty,
            $"{快照.当前视频流}:{快照.实际色彩模式}:{快照.HDR回退有效}:{快照.显示器峰值尼特}:{快照.HDR有效目标峰值尼特}")
        Dim 诊断文本 As String = If(获取诊断记录 Is Nothing, String.Empty, If(安全获取(获取诊断记录), String.Empty))
        Dim 签名 = If(信息 Is Nothing, "", $"{媒体路径}|{信息.格式}|{信息.文件大小}|{信息.时长100纳秒}|{HDR签名}|{String.Join(";", 信息.流.Select(Function(x) $"{x.索引}:{x.流ID}:{x.编码}:{x.比特率}:{x.流大小}:{x.位深度}:{x.标称帧率分子}/{x.标称帧率分母}:{x.HDR格式}:{x.HDR兼容规格}:{x.HDR处理说明}:{x.HDR10Plus应用版本}:{x.增强层解码像素格式}:{x.增强层硬件加速}:{x.制片显示器色彩原色}:{x.最大内容亮度}:{x.色彩模型}:{x.色度抽样}:{x.色彩签名}:{x.场序}:{x.原始采样位数}:{x.未压缩内容MD5}"))}|dyn:{动态亮度已取}:{动态亮度版本}:{动态亮度窗口数}:{动态亮度目标尼特}:{动态亮度峰值尼特}:{动态亮度特性}:{动态亮度曲线峰值尼特}|diag:{诊断文本}")
        If 签名 = 元数据签名 Then Return
        元数据签名 = 签名
        ' 重建前捕获选中项的稳定标识（分组名 + 首子项文本），填充完成后恢复；
        ' 条目已不存在（换片、行消失）则自然放弃，不报错。
        Dim 选中标识 As New HashSet(Of String)(StringComparer.Ordinal)
        For Each 选中项 In UltraDetailListView1.SelectedItems
            选中标识.Add($"{选中项.GroupName}|{If(选中项.SubItems.Count > 0, 选中项.SubItems(0).Text, String.Empty)}")
        Next
        UltraDetailListView1.BeginUpdate()
        Try
            UltraDetailListView1.Groups.Clear() : UltraDetailListView1.Items.Clear()
            If 信息 Is Nothing Then 添加分组条目("empty", "媒体信息", "状态", "尚未打开媒体") : Return
            添加分组("general", "常规")
            添加条目("general", "格式", 容器格式(信息))
            添加条目("general", "格式配置档次", 容器配置档次(信息))
            添加条目("general", "编码 ID", 容器编码ID(信息))
            添加条目("general", "文件大小", 大小(信息.文件大小))
            添加条目("general", "时长", 时间(信息.时长))
            添加条目("general", "总体码率模式", If(信息.比特率 > 0, "可变", "—"))
            添加条目("general", "总体码率", 比特率(信息.比特率))
            Dim 首个视频 = 信息.流.FirstOrDefault(Function(x) x.类型.Equals("video", StringComparison.OrdinalIgnoreCase) AndAlso Not x.是封面图)
            添加条目("general", "帧率", If(首个视频 Is Nothing, "—", 帧率分数(首个视频)))
            添加条目("general", "写入应用", 元数据值(信息.元数据, "encoder"))

            Dim 视频序号 As Integer = 0, 音频序号 As Integer = 0
            For Each 流 In 信息.流.Where(Function(x) Not x.是封面图 OrElse Not x.类型.Equals("video", StringComparison.OrdinalIgnoreCase)).OrderBy(Function(x) x.索引)
                Dim 是视频 = 流.类型.Equals("video", StringComparison.OrdinalIgnoreCase)
                Dim 是音频 = 流.类型.Equals("audio", StringComparison.OrdinalIgnoreCase)
                If Not 是视频 AndAlso Not 是音频 Then Continue For
                If 是视频 Then 视频序号 += 1 Else 音频序号 += 1
                Dim group = $"stream-{流.索引}"
                Dim groupText = If(是视频, "视频" & If(视频序号 > 1, $" #{视频序号}", ""), "音频" & If(音频序号 > 1, $" #{音频序号}", ""))
                添加分组(group, groupText)
                If 是视频 Then
                    添加条目(group, "ID", If(流.流ID >= 0, 流.流ID.ToString(), 流.索引.ToString()))
                    添加条目(group, "格式", 流格式(流))
                    添加条目(group, "格式信息", 流格式信息(流))
                    添加条目(group, "格式配置档次", 视频配置档次(流))
                    添加条目如果有值(group, "HDR 格式", 流.HDR格式)
                    添加条目如果有值(group, "HDR 兼容基础", 流.HDR兼容规格)
                    Dim 当前流 = 快照 IsNot Nothing AndAlso 快照.当前视频流 = 流.索引
                    添加条目如果有值(group, "HDR 处理路径", 流.HDR处理说明)
                    If 快照 IsNot Nothing AndAlso 快照.当前视频流 = 流.索引 Then
                        ' 以当前流快照为准：HDR10+ 保持超时后内核会清掉流级动态状态，
                        ' 这里不能继续沿用媒体信息 JSON 里的旧 `动态HDR元数据`。
                        添加条目如果有值(group, "动态 HDR 映射", If(快照.动态HDR元数据有效, "动态元数据已启用", String.Empty))
                        If 动态亮度已取 Then
                            Dim 版本 = If(动态亮度版本 >= 0, 动态亮度版本, 流.HDR10Plus应用版本)
                            Dim 是2094_50 = (快照.HDR规格 = HDR格式.SMPTE2094App5) OrElse
                                (动态亮度特性 And 原生动态色调映射特性.SMPTE2094_50余量映射) <> 0 OrElse
                                String.Equals(流.HDR格式, "Eclipsa Video (2094-50)", StringComparison.Ordinal)
                            If 版本 >= 0 Then
                                If 是2094_50 Then
                                    添加条目如果有值(group, "2094-50 版本", $"application_version={版本}（ST 2094-50 Application #5 / Eclipsa Video）")
                                Else
                                    添加条目如果有值(group, "HDR10+ 版本", HDR10Plus版本说明(版本))
                                End If
                            End If
                            Dim 范围 As New System.Collections.Generic.List(Of String)
                            If 动态亮度峰值尼特 > 0 Then 范围.Add($"场景峰值 {动态亮度峰值尼特} cd/m²")
                            If 动态亮度目标尼特 > 0 Then 范围.Add($"目标显示 {动态亮度目标尼特} cd/m²")
                            If 动态亮度窗口数 > 0 Then 范围.Add($"{动态亮度窗口数} 个处理窗口")
                            If 动态亮度曲线峰值尼特 > 0 Then 范围.Add($"曲线峰值 {动态亮度曲线峰值尼特} cd/m²")
                            添加条目如果有值(group, "动态亮度范围", String.Join("，", 范围))
                        End If
                        If 动态亮度特性 <> 0 Then 添加条目如果有值(group, "动态映射生效", 动态映射特性说明(动态亮度特性))
                        If 快照.实际色彩模式 = 色彩输出模式.峰值映射HDR Then
                            If 快照.显示器峰值尼特 > 0 Then
                                添加条目(group, "HDR 显示范围", $"峰值 {快照.显示器峰值尼特:0} cd/m²，全屏 {快照.显示器全屏峰值尼特:0} cd/m²")
                            End If
                            If 快照.HDR有效目标峰值尼特 > 0 Then 添加条目(group, "HDR 有效目标", $"{快照.HDR有效目标峰值尼特:0} cd/m²")
                        End If
                        If 快照.HDR回退有效 Then 添加条目(group, "HDR 回退", "是")
                    ElseIf 流.HDR回退 Then
                        添加条目(group, "HDR 回退", "是")
                    End If
                    添加条目(group, "编码 ID", 空值(流.编码标签, 流.编码))
                    添加条目(group, "时长", 时间(TimeSpan.FromTicks(Math.Max(0L, 流.时长100纳秒))))
                    添加条目(group, "码率", 比特率(流.比特率))
                    添加条目(group, "宽度", If(流.宽度 > 0, $"{流.宽度} 像素", "—"))
                    添加条目(group, "高度", If(流.高度 > 0, $"{流.高度} 像素", "—"))
                    添加条目(group, "显示宽高比", 宽高比(流.显示宽高比分子, 流.显示宽高比分母, 流.宽度, 流.高度))
                    添加条目(group, "帧率模式", If(流.帧率模式 = "constant", "恒定", If(流.帧率模式 = "variable", "可变", "—")))
                    添加条目(group, "帧率", 帧率分数(流))
                    添加条目(group, "色彩模型", 空值(流.色彩模型))
                    添加条目(group, "色度", 空值(流.色度抽样))
                    添加条目(group, "位深", 位深(流))
                    添加条目(group, "扫描类型", 扫描类型(流.场序))
                    添加条目如果有值(group, "位/像素/帧", 位像素帧(流))
                    添加条目如果有值(group, "流大小", 流大小(流, 信息.文件大小))
                    添加条目如果有值(group, "写入库", 元数据值(流.元数据, "encoder", "writing_library"))
                    ' 声明值优先；声明缺席时回退到内核实际应用的转换基础并标注来源，
                    ' 与信息图层共用 色彩表述 的同一套口径，避免两处漂移。
                    Dim 色彩标准文本 = 色彩表述.色彩标准显示(流.色彩原色, 流.色彩原色应用, 流.色彩原色应用来源)
                    Dim 传输曲线文本 = 色彩表述.传输曲线显示(流.色彩传递, 流.色彩传递应用, 流.色彩传递应用来源)
                    Dim 色彩矩阵文本 = 色彩表述.色彩矩阵显示(流.色彩空间, 流.色彩空间应用, 流.色彩空间应用来源)
                    Dim 色彩范围文本 = 色彩表述.色彩范围显示(流.色彩范围, 流.色彩范围应用, 流.色彩范围应用来源)
                    添加条目(group, "色彩标准", 色彩标准文本)
                    添加条目(group, "传输曲线", 传输曲线文本)
                    添加条目(group, "色彩矩阵", 色彩矩阵文本)
                    添加条目(group, "色彩范围", 色彩范围文本)
                    添加条目如果有值(group, "制片显示器色彩原色", 流.制片显示器色彩原色)
                    ' 亮度不在色彩段重复：HDR 那一行已经给出源峰值与显示目标（尼特）。
                    添加条目如果有值(group, "编码配置盒", 流.编码配置盒)
                Else
                    添加条目(group, "ID", If(流.流ID >= 0, 流.流ID.ToString(), 流.索引.ToString()))
                    添加条目(group, "格式", 流格式(流))
                    添加条目(group, "格式信息", 流格式信息(流))
                    添加条目(group, "编码 ID", 空值(流.编码标签, 流.编码))
                    添加条目(group, "时长", 时间(TimeSpan.FromTicks(Math.Max(0L, 流.时长100纳秒))))
                    添加条目(group, "码率模式", If(流.无损 AndAlso 流.比特率 > 0, "可变", "—"))
                    添加条目(group, "码率", 比特率(流.比特率))
                    添加条目(group, "声道数", If(流.声道数 > 0, $"{流.声道数} 声道", "—"))
                    添加条目(group, "声道布局", 空值(流.声道布局))
                    添加条目(group, "采样率", 采样率(流.采样率))
                    添加条目(group, "位深", 位深(流))
                    ' 有损是常态，不是需要标注的例外；只有无损才值得一行。
                    If 流.无损 OrElse 流.压缩模式 = "无损" Then
                        添加条目(group, "压缩模式", "无损")
                    End If
                    添加条目如果有值(group, "流大小", 流大小(流, 信息.文件大小))
                    添加条目(group, "默认", If(流.是默认流, "是", "否"))
                    添加条目如果有值(group, "未压缩内容 MD5", 流.未压缩内容MD5)
                End If
            Next
            ' 报错相关：本次播放内核记录的就地诊断（只驻内存、不落盘），固定放在列表最下方。
            添加分组("diagnostics", "报错相关")
            Dim 诊断行 = If(String.IsNullOrWhiteSpace(诊断文本),
                Array.Empty(Of String)(),
                诊断文本.Split(New Char() {ControlChars.Cr, ControlChars.Lf}, StringSplitOptions.RemoveEmptyEntries))
            If 诊断行.Length = 0 Then
                添加条目("diagnostics", "诊断", "无")
            Else
                For i = 0 To 诊断行.Length - 1
                    Dim 内容 = 诊断行(i).Trim()
                    If 内容.Length = 0 Then Continue For
                    添加条目("diagnostics", If(诊断行.Length > 1, $"诊断 {i + 1}", "诊断"), 内容)
                Next
            End If
            ' 恢复重建前的选中（EndUpdate 统一重建选中索引，比逐条刷新便宜）。
            If 选中标识.Count > 0 Then
                For Each 项 In UltraDetailListView1.Items
                    If 选中标识.Contains($"{项.GroupName}|{If(项.SubItems.Count > 0, 项.SubItems(0).Text, String.Empty)}") Then 项.Selected = True
                Next
            End If
        Finally
            UltraDetailListView1.EndUpdate() : UltraDetailListView1.RefreshItems()
        End Try
    End Sub

    Friend Shared Function HDR10Plus版本说明(版本 As Integer) As String
        Select Case 版本
            Case 0 : Return "v0（ST 2094-40 早期版：支持多窗口、椭圆选择、实际峰值表与饱和度权重）"
            Case 1 : Return "v1（application_version=1，现行 CTA-861-H 单窗口）"
            Case Else : Return $"v{版本}"
        End Select
    End Function

    ''' <summary>片内映射实际生效特性说明；曲线未应用时返回空串（纯函数供测试）。</summary>
    Friend Shared Function 动态映射特性说明(特性 As UInteger) As String
        If (特性 And 原生动态色调映射特性.曲线已应用) = 0 Then Return String.Empty
        Dim 输出目标 = If((特性 And 原生动态色调映射特性.HDR输出映射) <> 0, "HDR 输出片内映射", "SDR 输出片内映射")
        Dim 项目 As New System.Collections.Generic.List(Of String)
        If (特性 And 原生动态色调映射特性.局部窗口) <> 0 Then 项目.Add("局部窗口")
        If (特性 And 原生动态色调映射特性.椭圆选择器) <> 0 Then 项目.Add("椭圆选择")
        If (特性 And 原生动态色调映射特性.目标实际峰值表) <> 0 Then 项目.Add("目标实际峰值表")
        If (特性 And 原生动态色调映射特性.母版实际峰值表) <> 0 Then 项目.Add("母版实际峰值表")
        If (特性 And 原生动态色调映射特性.饱和度映射) <> 0 Then 项目.Add("饱和度映射")
        If (特性 And 原生动态色调映射特性.SMPTE2094_50余量映射) <> 0 Then 项目.Add("2094-50 余量自适应")
        Return If(项目.Count = 0, 输出目标, $"{输出目标}（{String.Join("、", 项目)}）")
    End Function

    Private Sub 添加分组(name As String, text As String)
        UltraDetailListView1.Groups.Add(New LakeUI.UltraDetailListView.ListGroup(name, text))
    End Sub

    Private Sub 添加条目(group As String, name As String, value As String)
        If String.IsNullOrWhiteSpace(value) OrElse value.Trim() = "—" Then Return
        UltraDetailListView1.Items.Add(New LakeUI.UltraDetailListView.ListItem(New LakeUI.UltraDetailListView.ListSubItem($"{name}：{value}")) With {.GroupName = group})
    End Sub
    Private Sub 添加条目如果有值(group As String, name As String, value As String)
        添加条目(group, name, value)
    End Sub
    Private Sub 添加分组条目(group As String, groupText As String, name As String, value As String)
        添加分组(group, groupText) : 添加条目(group, name, value)
    End Sub
    Private Sub 调整左栏宽度()
        If 输出音频响度计 Is Nothing OrElse Panel1 Is Nothing Then Return
        Dim 输出布局 = 输出音频响度计.DeviceLayout
        If 输出布局 Is Nothing OrElse 输出布局.ClientSize.Width <= 0 Then Return
        Dim contentWidth = 输出音频响度计.Controls.OfType(Of Control)().
            Where(Function(x) x.Dock = DockStyle.Left).Sum(Function(x) x.Width)
        If contentWidth <= 0 Then Return
        ' Control.Width / Padding / ClientSize 是设备像素，LakeUI 逻辑 Width 不是；
        ' 混用会在高 DPI 下把左栏放大约一倍，在卡片右侧留下大量空白并挤占右栏。
        Dim 左栏布局 = Panel1.DeviceLayout
        Dim targetWidth = Math.Max(左栏布局.Padding.Horizontal + contentWidth,
                                   左栏布局.Width + contentWidth - 输出布局.ClientSize.Width)
        ' Keep the panel wide enough for its fixed-width meters, but don't pin
        ' MinimumSize to a previous DPI's width: that prevented shrinking after
        ' moving the window back to a lower-DPI monitor.
        If 左栏布局.MinimumSize.Width <> targetWidth Then
            左栏布局.MinimumSize = New Size(targetWidth, 左栏布局.MinimumSize.Height)
        End If
        If 左栏布局.Width <> targetWidth Then 左栏布局.Width = targetWidth
    End Sub

    Private Sub 调整列表列宽()
        If UltraDetailListView1 Is Nothing OrElse UltraDetailListView1.Columns.Count = 0 OrElse
           UltraDetailListView1.ClientSize.Width <= 0 Then Return
        Dim dpi = Math.Max(1, LakeUI.D3D_D2DInterop.GetCurrentDpi(UltraDetailListView1))
        Dim scale = CSng(dpi) / 96.0F * LakeUI.GlobalOptions.UIScale
        UltraDetailListView1.Columns(0).Width = 计算媒体参数列宽(
            UltraDetailListView1.DeviceLayout.ClientSize.Width, UltraDetailListView1.DeviceLayout.Padding.Horizontal,
            UltraDetailListView1.BorderSize, UltraDetailListView1.BorderRadius,
            UltraDetailListView1.ScrollBarWidth, scale)
    End Sub

    ''' <summary>
    ''' Keeps the single detail column inside the same device-pixel content area
    ''' used by UltraDetailListView and its vertical scrollbar.
    ''' </summary>
    Friend Shared Function 计算媒体参数列宽(客户区宽度 As Integer, 水平内边距 As Integer,
                                         边框宽度 As Integer, 圆角半径 As Integer,
                                         滚动条宽度 As Integer, 有效缩放比例 As Single) As Integer
        If Not Single.IsFinite(有效缩放比例) OrElse 有效缩放比例 <= 0 Then
            Throw New ArgumentOutOfRangeException(NameOf(有效缩放比例))
        End If
        If 客户区宽度 < 0 OrElse 水平内边距 < 0 OrElse 边框宽度 < 0 OrElse
           圆角半径 < 0 OrElse 滚动条宽度 < 0 Then
            Throw New ArgumentOutOfRangeException(NameOf(客户区宽度), "布局尺寸不能为负数。")
        End If
        Dim borderInset = CInt(边框宽度 * 有效缩放比例)
        Dim radiusInset = CInt(圆角半径 * 有效缩放比例) \ 2
        Dim inset = Math.Max(borderInset, radiusInset)
        Dim scrollWidth = CInt(滚动条宽度 * 有效缩放比例)
        ' LakeUI expands TrackRect by Margin on both sides of the track.
        ' Margin is a device-pixel constant in the renderer.
        Dim scrollReserve = If(scrollWidth > 0,
                               scrollWidth + D3D_ScrollBarRenderer.Margin * 2, 0)
        Return Math.Max(1, 客户区宽度 - 水平内边距 - inset * 2 - scrollReserve)
    End Function

    Private Sub 更新实际帧率(snapshot As 播放器快照)
        Dim now = Stopwatch.GetTimestamp()
        If snapshot Is Nothing OrElse snapshot.状态 <> 播放状态.正在播放 Then
            上次视频帧次数 = If(snapshot Is Nothing, 0UL, snapshot.已呈现视频帧数)
            上次采样时钟 = now
            最近实际帧率 = 0
            Return
        End If

        Dim current = snapshot.已呈现视频帧数
        If 上次采样时钟 > 0 AndAlso now > 上次采样时钟 AndAlso current >= 上次视频帧次数 Then
            Dim elapsedSeconds = CDbl(now - 上次采样时钟) / Stopwatch.Frequency
            If elapsedSeconds >= 0.75R Then
                Dim value = CDbl(current - 上次视频帧次数) / elapsedSeconds
                最近实际帧率 = If(Double.IsFinite(value), value, 0)
            End If
        Else
            ' 播放新文件或渲染器重置后计数会回到零，从新的基线重新统计。
            最近实际帧率 = 0
        End If
        上次视频帧次数 = current
        上次采样时钟 = now
    End Sub

    Protected Overrides Function ProcessCmdKey(ByRef msg As Message, keyData As Keys) As Boolean
        If keyData = (Keys.Control Or Keys.C) AndAlso UltraDetailListView1 IsNot Nothing AndAlso
            UltraDetailListView1.ContainsFocus Then
            复制选中媒体参数()
            Return True
        End If
        Return MyBase.ProcessCmdKey(msg, keyData)
    End Function

    Private Sub 复制选中媒体参数()
        Dim selected = UltraDetailListView1.SelectedItems
        If selected Is Nothing OrElse selected.Count = 0 Then Return

        Dim groupTexts = UltraDetailListView1.Groups.ToDictionary(
            Function(group) group.Name,
            Function(group) 空值(group.Text, group.Name),
            StringComparer.Ordinal)
        Dim lines As New List(Of String)
        Dim previousGroup As String = Nothing
        For Each item In selected
            If Not String.Equals(previousGroup, item.GroupName, StringComparison.Ordinal) Then
                Dim groupText As String = Nothing
                If Not groupTexts.TryGetValue(item.GroupName, groupText) Then groupText = 空值(item.GroupName, "未分组")
                lines.Add($"【{groupText}】")
                previousGroup = item.GroupName
            End If
            lines.Add(String.Join(vbTab, item.SubItems.Select(Function(subItem) subItem.Text)))
        Next

        Try
            Clipboard.SetText(String.Join(Environment.NewLine, lines))
        Catch
            ' 剪贴板被其他进程暂时占用时保持界面与选择状态不变。
        End Try
    End Sub
    Private Shared Function 查找流(info As 媒体信息, snapshot As 播放器快照, type As String) As 媒体流信息
        If info Is Nothing Then Return Nothing
        Dim index = If(snapshot Is Nothing, -1, If(type = "video", snapshot.当前视频流, snapshot.当前音频流))
        Return info.流.FirstOrDefault(Function(x) x.类型.Equals(type, StringComparison.OrdinalIgnoreCase) AndAlso (index < 0 OrElse x.索引 = index) AndAlso (type <> "video" OrElse Not x.是封面图))
    End Function
    Private Shared Function 安全获取(Of T)(provider As Func(Of T)) As T
        If provider Is Nothing Then Return Nothing
        Try
            Return provider()
        Catch
            Return Nothing
        End Try
    End Function
    Private Shared Function 标签(name As String, value As String, color As String) As String
        Return $"<font color=""#AAB0B9"">{编码HTML(name)}：</font><font color=""{color}"">{编码HTML(If(value, "—"))}</font>"
    End Function
    Private Shared Function 编码HTML(value As String) As String
        Return If(value, String.Empty).Replace("&", "&amp;").Replace("<", "&lt;").Replace(">", "&gt;").Replace("""", "&quot;")
    End Function
    Private Shared Function 空值(value As String, Optional fallback As String = "—") As String
        Return If(String.IsNullOrWhiteSpace(value), fallback, value)
    End Function
    Private Shared Function 比特率(value As Long) As String
        Return If(value <= 0, "—", If(value >= 1000000, $"{value / 1000000.0R:F2} Mbps", $"{value / 1000.0R:F0} kbps"))
    End Function
    Private Shared Function 比特率(value As ULong) As String
        Return If(value = 0, "—", If(value >= 1000000UL, $"{value / 1000000.0R:F2} Mbps", $"{value / 1000.0R:F0} kbps"))
    End Function
    Private Shared Function 采样率(value As Integer) As String
        Return If(value > 0, $"{value / 1000.0R:0.##} kHz", "—")
    End Function
    Private Shared Function 位深(stream As 媒体流信息) As String
        If String.Equals(stream.类型, "audio", StringComparison.OrdinalIgnoreCase) Then
            Return 空值(音频采样格式化.输入位深(stream))
        End If
        Dim d = If(stream.位深度 > 0, stream.位深度, If(stream.原始采样位数 > 0, stream.原始采样位数, stream.编码采样位数))
        Return If(d > 0, $"{d}bit", 空值(stream.采样格式))
    End Function
    Private Shared Function 视频输入格式(stream As 媒体流信息) As String
        If stream Is Nothing Then Return "—"
        Dim parts As New List(Of String)
        If Not String.IsNullOrWhiteSpace(stream.像素格式) Then parts.Add(stream.像素格式)
        If stream.位深度 > 0 Then parts.Add($"{stream.位深度}bit")
        Return If(parts.Count > 0, String.Join(" | ", parts), "—")
    End Function
    Private Shared Function 视频输出格式(stream As 媒体流信息, snapshot As 播放器快照) As String
        If stream Is Nothing Then Return "—"
        Dim str As String = 输出色彩(stream, snapshot)
        Return If(String.IsNullOrWhiteSpace(str), "—", str)
    End Function
    Private Shared Function 音频输入格式(stream As 媒体流信息) As String
        Return $"{采样率(stream.采样率)} | {位深(stream)} | {声道(stream.声道数, stream.声道布局)}"
    End Function
    Private Shared Function 音频输出格式(stream As 媒体流信息) As String
        If stream Is Nothing OrElse stream.输出采样率 <= 0 Then Return "—"
        Dim bits = If(stream.输出有效采样位数 > 0, stream.输出有效采样位数, stream.输出采样位数)
        Dim sample = If(stream.输出浮点, $"{bits}bit 浮点", $"{bits}bit PCM")
        Return $"{采样率(stream.输出采样率)} | {sample} | {声道(stream.输出声道数, String.Empty)}"
    End Function
    Private Shared Function 声道(count As Integer, layout As String) As String
        Return If(count <= 0, "—", If(String.IsNullOrWhiteSpace(layout), $"{count} 声道", $"{count} 声道 ({layout})"))
    End Function
    Private Shared Function 帧率(value As Double) As String
        Return If(value > 0, $"{value:F3} fps", "—")
    End Function
    Private Shared Function 分辨率(w As Integer, h As Integer) As String
        Return If(w > 0 AndAlso h > 0, $"{w}×{h}", "—")
    End Function
    Private Shared Function 尺寸(value As Size) As String
        Return If(value.Width > 0 AndAlso value.Height > 0, $"{value.Width}×{value.Height}", "—")
    End Function
    Private Shared Function 时间(value As TimeSpan) As String
        Return If(value > TimeSpan.Zero, $"{CInt(Math.Floor(value.TotalHours)):00}:{value.Minutes:00}:{value.Seconds:00}.{value.Milliseconds:000}", "—")
    End Function
    Private Shared Function 大小(value As Long) As String
        Return If(value <= 0, "—", If(value >= 1073741824, $"{value / 1073741824.0R:F2} GiB", $"{value / 1048576.0R:F2} MiB"))
    End Function
    Private Shared Function 容器格式(info As 媒体信息) As String
        If info Is Nothing Then Return "—"
        If info.格式.IndexOf("mp4", StringComparison.OrdinalIgnoreCase) >= 0 OrElse info.格式.IndexOf("mov", StringComparison.OrdinalIgnoreCase) >= 0 Then Return "MPEG-4"
        Return 空值(info.格式全名, info.格式)
    End Function
    Private Shared Function 容器配置档次(info As 媒体信息) As String
        If info Is Nothing Then Return "—"
        Dim brand = info.格式编码ID.ToLowerInvariant()
        If brand = "isom" OrElse brand = "iso2" Then Return "Base Media"
        If brand = "iso6" Then Return "Base Media v6"
        Return 空值(info.格式全名, "—")
    End Function
    Private Shared Function 容器编码ID(info As 媒体信息) As String
        If info Is Nothing Then Return "—"
        Dim first = 空值(info.格式编码ID)
        If String.IsNullOrWhiteSpace(info.兼容品牌) Then Return first
        Dim brands = info.兼容品牌
        If brands.Length >= 4 Then
            Dim parts As New List(Of String)
            For i = 0 To brands.Length - 4 Step 4
                parts.Add(brands.Substring(i, 4))
            Next
            brands = String.Join("/", parts)
        End If
        Return If(first = "—", brands, $"{first} ({brands})")
    End Function
    Private Shared Function 流格式(stream As 媒体流信息) As String
        If stream Is Nothing Then Return "—"
        If String.Equals(stream.编码, "av1", StringComparison.OrdinalIgnoreCase) Then Return "AV1"
        If String.Equals(stream.编码, "h264", StringComparison.OrdinalIgnoreCase) Then Return "AVC"
        If String.Equals(stream.编码, "hevc", StringComparison.OrdinalIgnoreCase) Then Return "HEVC"
        If String.Equals(stream.编码, "flac", StringComparison.OrdinalIgnoreCase) Then Return "FLAC"
        Return 空值(stream.编码).ToUpperInvariant()
    End Function
    Private Shared Function 流格式信息(stream As 媒体流信息) As String
        If stream Is Nothing Then Return "—"
        If stream.编码.Equals("av1", StringComparison.OrdinalIgnoreCase) Then Return "AOMedia Video 1"
        If stream.编码.Equals("flac", StringComparison.OrdinalIgnoreCase) Then Return "Free Lossless Audio Codec"
        Return 空值(stream.编码全名)
    End Function
    Private Shared Function 视频配置档次(stream As 媒体流信息) As String
        If stream Is Nothing Then Return "—"
        Dim profile = 空值(stream.配置档次)
        If stream.编码.Equals("av1", StringComparison.OrdinalIgnoreCase) AndAlso stream.编码级别 > 0 Then
            Dim level = If(stream.编码级别 = 12, "5.0", If(stream.编码级别 = 13, "5.1", If(stream.编码级别 = 14, "5.2", stream.编码级别.ToString())))
            Return If(profile = "—", $"L{level}", $"{profile}@L{level}")
        End If
        Return profile
    End Function
    Private Shared Function 帧率分数(stream As 媒体流信息) As String
        If stream Is Nothing Then Return "—"
        Dim value = If(stream.标称帧率分母 > 0, CDbl(stream.标称帧率分子) / stream.标称帧率分母, stream.平均帧率)
        If value <= 0 Then Return "—"
        If stream.标称帧率分子 > 0 AndAlso stream.标称帧率分母 > 0 Then Return $"{value:F3} ({stream.标称帧率分子}/{stream.标称帧率分母}) FPS"
        Return $"{value:F3} FPS"
    End Function
    Private Shared Function 宽高比(numerator As Integer, denominator As Integer, width As Integer, height As Integer) As String
        If numerator > 0 AndAlso denominator > 0 Then Return $"{numerator}:{denominator}"
        If width > 0 AndAlso height > 0 Then Return $"{CDbl(width) / height:0.##}:1"
        Return "—"
    End Function
    Private Shared Function 扫描类型(fieldOrder As Integer) As String
        ' AVFieldOrder（libavcodec/defs.h）：0 未指定、1 逐行、2 TT、3 BB、4 TB、5 BT。
        ' 后四者都是隔行，差别只在先编码与先显示的是哪一场，用户口径只区分逐行/隔行。
        Select Case fieldOrder
            Case 1 : Return "Progressive"
            Case 2, 3, 4, 5 : Return "Interlaced"
            Case Else : Return "—"
        End Select
    End Function
    Private Shared Function 位像素帧(stream As 媒体流信息) As String
        If stream Is Nothing OrElse stream.宽度 <= 0 OrElse stream.高度 <= 0 OrElse stream.比特率 <= 0 Then Return ""
        Dim fps = If(stream.标称帧率分母 > 0, stream.标称帧率, stream.平均帧率)
        If fps <= 0 Then Return ""
        Return $"{stream.比特率 / (CDbl(stream.宽度) * stream.高度 * fps):0.000}"
    End Function
    Private Shared Function 流大小(stream As 媒体流信息, totalBytes As Long) As String
        If stream Is Nothing OrElse stream.流大小 <= 0 Then Return ""
        Dim percent = If(totalBytes > 0, stream.流大小 * 100.0R / totalBytes, 0.0R)
        Return $"{大小(stream.流大小)} ({percent:0}%)"
    End Function
    Private Shared Function 元数据值(values As Dictionary(Of String, String), ParamArray keys As String()) As String
        If values Is Nothing Then Return "—"
        For Each key In keys
            Dim value As String = Nothing
            If values.TryGetValue(key, value) AndAlso Not String.IsNullOrWhiteSpace(value) Then Return value
        Next
        Return "—"
    End Function
    ' 色彩范围/色彩标准/传输曲线/色彩矩阵的标准表述统一在 色彩表述 模块
    ' （Core\色彩表述.vb）：媒体信息窗体与信息图层共用一份映射，口径不漂移。
    Private Shared Function 输出色彩(stream As 媒体流信息, snapshot As 播放器快照) As String
        If stream Is Nothing Then Return "—"
        Dim sourceBits = If(stream.位深度 > 0, stream.位深度, stream.解码输出位深度)
        Dim hdr = snapshot IsNot Nothing AndAlso snapshot.实际色彩模式 = 色彩输出模式.峰值映射HDR
        ' 链是 HDR 链不等于源是 HDR：默认策略会把位深 >8 的 SDR 源放上 16bit scRGB 链。
        Dim 源HDR = snapshot IsNot Nothing AndAlso snapshot.是HDR源
        Dim outputBits = If(snapshot Is Nothing OrElse snapshot.视频输出位深度 <= 0,
            If(hdr, 16, If(sourceBits > 8, 10, 8)), snapshot.视频输出位深度)
        If outputBits >= 16 Then Return $"scRGB FP16(16bit) | {(If(源HDR, "HDR 线性", "SDR 源走 scRGB（高位深）"))}"
        If outputBits >= 10 Then Return $"RGB10A2(10bit) | {(If(源HDR, "HDR PQ", "SDR"))}"
        Return $"BGRA8(8bit) | {(If(hdr, "HDR 转 SDR", "SDR"))}"
    End Function
End Class
