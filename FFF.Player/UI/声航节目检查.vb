Option Strict On
Imports System.IO
Imports System.Diagnostics
Imports System.Runtime.InteropServices
Imports System.Text
Imports System.Text.Json
Imports System.Threading
Imports System.Threading.Tasks

''' <summary>独立只读音轨检查。当前文件与绝对秒跳转委托只在 UI 线程调用。</summary>
Friend NotInheritable Class 声航节目检查
    Inherits LakeUI.ModernPanel

    Private Enum 消息类型 As Integer
        轮询
        音轨
        进度
        格式
        真峰超限
        静音候选
        瞬时响度超限
        负相关候选
        时间戳缺口
        汇总
        错误
        Presentation
        Reference
    End Enum

    <StructLayout(LayoutKind.Sequential)>
    Private Structure 记录
        Public 类型 As 消息类型
        Public 索引 As Integer
        Public 起点, 终点, 值, 阈值 As Double
        Public 文字 As IntPtr
    End Structure

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 接收器(上下文 As IntPtr, ByRef 项 As 记录) As Integer

    <DllImport("FFF.Native.dll", EntryPoint:="FFF3FP_MonitorScan", CallingConvention:=CallingConvention.Cdecl,
               CharSet:=CharSet.Unicode, ExactSpelling:=True)>
    Private Shared Function 检查文件(路径 As String, 流 As Integer, 起点 As Double, 终点 As Double,
                                 真峰 As Double, 静音 As Double, 持续 As Double, 瞬时 As Double,
                                 回调 As 接收器, 上下文 As IntPtr) As Integer
    End Function

    <DllImport("FFF.Native.dll", EntryPoint:="FFF3FP_MonitorScanSources", CallingConvention:=CallingConvention.Cdecl,
               CharSet:=CharSet.Unicode, ExactSpelling:=True)>
    Private Shared Function 读取来源(路径 As String, 回调 As 接收器, 上下文 As IntPtr) As Integer
    End Function

    <DllImport("FFF.Native.dll", EntryPoint:="FFF3FP_MonitorScanPresentation", CallingConvention:=CallingConvention.Cdecl,
               CharSet:=CharSet.Unicode, ExactSpelling:=True)>
    Private Shared Function 检查呈现(路径 As String, PresentationID As UInteger, 起点 As Double, 终点 As Double,
                                  真峰 As Double, 静音 As Double, 持续 As Double, 瞬时 As Double,
                                  回调 As 接收器, 上下文 As IntPtr) As Integer
    End Function

    Private NotInheritable Class 检查来源
        Public 流索引 As Integer = -1
        Public PresentationID As UInteger?
        Public 名称 As String = ""
        Public Overrides Function ToString() As String
            Return 名称
        End Function
    End Class

    Private NotInheritable Class 线索
        Public 类别, 声道, 单位 As String
        Public 开始秒, 结束秒, 实测, 阈值 As Double
        Public 有效 As Boolean = True
        Public Overrides Function ToString() As String
            Return $"{开始秒:F3} – {结束秒:F3} s    {类别} · {声道}    {实测:F2} {单位}    阈值 {阈值:G4}"
        End Function
    End Class

    Private NotInheritable Class 检查报告
        Public 算法 As String = "3FP LoudnessMeter · K / gated I / LRA / 4x TP · QC v1"
        Public 测点 As String = "源音轨解码 PCM · 非设备输出 · 目标参考，非合规认证"
        Public 规则 As String = "100 ms 窗；TP / 静音样峰 / M / FL-FR 释放滞回 0.2 dB / 1 dB / 0.5 LU / 0.1；负相关 < -0.5 持续 0.5 s，两路 RMS > -60 dBFS；缺口不补零"
        Public 文件 As String
        Public 字节 As Long
        Public 修改时间UTC As DateTime
        Public 流索引 As Integer = -1
        Public PresentationID As UInteger?
        Public Presentation序号 As Integer?
        Public Presentation元素数 As Integer?
        Public Programme参考版本 As Integer?
        Public 作者增益协议 As Integer?
        Public 来源名称 As String = ""
        Public 请求起点秒, 请求终点秒或零至末尾, 真峰阈值, 静音阈值, 静音持续秒, 瞬时阈值 As Double
        Public 采样率, 声道数 As Integer
        Public 布局, 时间依据 As String
        Public 首样本秒, 结束秒, 有效时长秒, 最大真峰DBTP, 最大样峰DBFS As Double
        Public 门控块数 As Long
        Public 综合LUFS, 范围LU As Double?
        Public 事件 As New List(Of 线索)()
        Public 忽略事件数 As Integer
    End Class

    Private NotInheritable Class 作业
        Public ReadOnly 报告 As New 检查报告()
        Public ReadOnly 来源 As New List(Of 检查来源)()
        Public 探测 As Boolean
        Public 令牌 As CancellationToken
        Public 反馈 As IProgress(Of String)
        Private 原因 As String = ""
        Private 上次进度 As Long = -1000
        Private ReadOnly 时钟 As Stopwatch = Stopwatch.StartNew()

        Private Function 接收(上下文 As IntPtr, ByRef 项 As 记录) As Integer
            If 令牌.IsCancellationRequested Then Return 1
            If 项.类型 = 消息类型.轮询 Then Return 0
            Try
                Dim 文 = If(Marshal.PtrToStringUTF8(项.文字), "")
                Select Case 项.类型
                    Case 消息类型.音轨
                        来源.Add(New 检查来源 With {.流索引 = 项.索引,
                            .名称 = $"音轨 #{项.索引} · {文} · {项.阈值} ch · {项.值} Hz"})
                    Case 消息类型.Presentation
                        If 项.值 < 0 OrElse 项.值 > UInteger.MaxValue OrElse 项.值 <> Math.Truncate(项.值) Then Throw New IOException("内核返回无效 Presentation ID。")
                        Dim ID = CUInt(项.值)
                        If 探测 Then
                            来源.Add(New 检查来源 With {.PresentationID = ID,
                                .名称 = $"{文} · {项.阈值} 元素 · Programme 7.1.4"})
                        Else
                            If Not 报告.PresentationID.HasValue OrElse 报告.PresentationID.Value <> ID Then Throw New IOException("Presentation 与请求不一致。")
                            报告.Presentation序号 = 项.索引
                            报告.Presentation元素数 = CInt(项.阈值)
                        End If
                    Case 消息类型.Reference
                        报告.Programme参考版本 = CInt(项.值)
                        报告.作者增益协议 = CInt(项.阈值)
                        报告.测点 = 文 & " · 源采样率 · 目标参考，非合规认证"
                    Case 消息类型.进度
                        If 时钟.ElapsedMilliseconds - 上次进度 >= 200 Then
                            上次进度 = 时钟.ElapsedMilliseconds
                            反馈.Report($"正在解码 {项.起点:F1} s" & If(项.终点 > 0, $" / 约 {项.终点:F1} s", "") & If(项.起点 < 报告.请求起点秒, " · 区间前预读", ""))
                        End If
                    Case 消息类型.格式
                        If Not 报告.PresentationID.HasValue Then 报告.流索引 = 项.索引
                        报告.采样率 = CInt(项.值)
                        报告.声道数 = CInt(项.阈值)
                        报告.布局 = 文
                    Case 消息类型.汇总
                        If 文 = "peaks" Then
                            报告.有效时长秒 = 项.起点
                            报告.门控块数 = CLng(项.终点)
                            报告.最大真峰DBTP = 项.值
                            报告.最大样峰DBFS = 项.阈值
                            If 报告.门控块数 = 0 Then 报告.综合LUFS = Nothing
                            If 报告.有效时长秒 < 4 OrElse 报告.门控块数 = 0 Then 报告.范围LU = Nothing
                        Else
                            报告.时间依据 = 文
                            报告.首样本秒 = 项.起点
                            报告.结束秒 = 项.终点
                            报告.综合LUFS = 项.值
                            报告.范围LU = 项.阈值
                        End If
                    Case 消息类型.错误
                        原因 = 文 & If(项.索引 < 0, $" ({项.索引})", "")
                    Case 消息类型.真峰超限 To 消息类型.时间戳缺口
                        If 报告.事件.Count >= 50000 Then
                            报告.忽略事件数 += 1
                            Return 0
                        End If
                        Dim 单位 = {"dBTP", "dBFS", "LUFS", "r", "s"}
                        报告.事件.Add(New 线索 With {
                            .类别 = 项.类型.ToString(), .开始秒 = 项.起点, .结束秒 = 项.终点,
                            .实测 = 项.值, .阈值 = 项.阈值, .单位 = 单位(CInt(项.类型) - CInt(消息类型.真峰超限)),
                            .声道 = If(项.类型 = 消息类型.负相关候选, "FL/FR", "全轨")})
                End Select
                Return 0
            Catch ex As Exception
                原因 = ex.Message
                Return 1 ' 禁止托管异常穿过原生回调
            End Try
        End Function

        Public Sub 执行()
            令牌.ThrowIfCancellationRequested()
            Dim 文件信息 As New FileInfo(报告.文件)
            If Not Path.IsPathFullyQualified(报告.文件) OrElse 报告.文件.StartsWith("\", StringComparison.Ordinal) Then Throw New IOException("仅支持本地磁盘文件。")
            Dim rc As Integer
            If 探测 Then
                rc = 读取来源(报告.文件, AddressOf 接收, IntPtr.Zero)
            ElseIf 报告.PresentationID.HasValue Then
                rc = 检查呈现(报告.文件, 报告.PresentationID.Value, 报告.请求起点秒, 报告.请求终点秒或零至末尾,
                            报告.真峰阈值, 报告.静音阈值, 报告.静音持续秒, 报告.瞬时阈值, AddressOf 接收, IntPtr.Zero)
            Else
                rc = 检查文件(报告.文件, 报告.流索引, 报告.请求起点秒, 报告.请求终点秒或零至末尾,
                            报告.真峰阈值, 报告.静音阈值, 报告.静音持续秒, 报告.瞬时阈值, AddressOf 接收, IntPtr.Zero)
            End If
            令牌.ThrowIfCancellationRequested()
            If 原因.Length > 0 Then Throw New IOException(原因)
            If rc <> 0 Then Throw New IOException(If(rc = -9, "已有离线检查在运行。", $"检查失败 ({rc})"))
            If Not 探测 AndAlso (报告.字节 <> 文件信息.Length OrElse 报告.修改时间UTC <> 文件信息.LastWriteTimeUtc) Then
                Throw New IOException("文件在读取音轨后发生变化，请重新选择文件。")
            End If
            报告.字节 = 文件信息.Length
            报告.修改时间UTC = 文件信息.LastWriteTimeUtc
            报告.事件.Sort(Function(a, b) a.开始秒.CompareTo(b.开始秒))
        End Sub
    End Class

    Private 获取路径 As Func(Of String)
    Private 定位 As Action(Of Double)
    Private 本地路径 As String = ""
    Private 任务源 As CancellationTokenSource
    Private 探测结果, 结果 As 检查报告
    Private ReadOnly 来源 As New List(Of 检查来源)()
    Private Shared ReadOnly 背景色 As Color = 声航界面主题.背景
    Private Shared ReadOnly 表面色 As Color = 声航界面主题.表面
    Private Shared ReadOnly 正文色 As Color = 声航界面主题.正文
    Private Shared ReadOnly 次字色 As Color = 声航界面主题.次要
    Private Shared ReadOnly 分组标题字体 As New Font("Microsoft YaHei UI", 9.0F, FontStyle.Bold)
    Private ReadOnly 轨道 As New LakeUI.ModernComboBox With {.Size = New Size(300, 32), .BackColor = Color.Transparent, .BackColor1 = 表面色,
        .ForeColor = 正文色, .Editable = False, .BorderColor = Color.FromArgb(64, 64, 64), .BorderColorFocus = Color.OliveDrab, .BorderSize = 1, .BorderRadius = 5}
    Private ReadOnly 清单 As New LakeUI.ModernListBox With {.Dock = DockStyle.Fill, .ItemHeight = 30, .BackColor = Color.Transparent, .BackColor1 = 表面色,
        .ForeColor = 正文色, .ItemSelectedColor = Color.FromArgb(40, 220, 220, 220)}
    Private ReadOnly 文件名 As New LakeUI.HtmlColorLabel With {.Dock = DockStyle.Fill, .Height = 26, .ForeColor = 声航界面主题.强调, .TextAlign = LakeUI.HtmlColorLabel.TextAlignEnum.MiddleLeft}
    Private ReadOnly 状态 As New LakeUI.HtmlColorLabel With {.Dock = DockStyle.Fill, .ForeColor = 正文色, .TextAlign = LakeUI.HtmlColorLabel.TextAlignEnum.MiddleLeft}
    Private ReadOnly 起点 As LakeUI.ModernNumericUpDown = 数字(0, 9999999, 0, 3)
    Private ReadOnly 终点 As LakeUI.ModernNumericUpDown = 数字(0, 9999999, 0, 3)
    Private ReadOnly 真峰 As LakeUI.ModernNumericUpDown = 数字(-60, 12, -1, 1)
    Private ReadOnly 静音 As LakeUI.ModernNumericUpDown = 数字(-119, 0, -60, 1)
    Private ReadOnly 持续 As LakeUI.ModernNumericUpDown = 数字(0.1D, 3600, 2, 1)
    Private ReadOnly 瞬时 As LakeUI.ModernNumericUpDown = 数字(-70, 12, -15, 1)
    Private ReadOnly 参数区 As New FlowLayoutPanel With {.Dock = DockStyle.Fill, .AutoSize = True, .WrapContents = True, .BackColor = 表面色,
        .Padding = New Padding(6), .Margin = New Padding(0, 3, 0, 3)}
    Private ReadOnly 扫描 As LakeUI.ModernButton = 按钮("开始检查", True)
    Private ReadOnly 停止 As LakeUI.ModernButton = 按钮("取消")
    Private ReadOnly 保存 As LakeUI.ModernButton = 按钮("导出报告")

    Private Shared Function 数字(下界 As Decimal, 上界 As Decimal, 初始 As Decimal, 位 As Integer) As LakeUI.ModernNumericUpDown
        Return New LakeUI.ModernNumericUpDown With {.Minimum = CDbl(下界), .Maximum = CDbl(上界), .Value = CDbl(初始), .DecimalPlaces = 位,
            .Increment = CDbl(If(位 = 1, 0.1D, 1D)), .Size = New Size(If(位 = 3, 136, 104), 32), .BackColor = Color.Transparent,
            .BackColor1 = 表面色, .BorderColor = Color.FromArgb(64, 64, 64), .BorderColorFocus = Color.OliveDrab,
            .BorderSize = 1, .BorderRadius = 5, .ForeColor = 正文色}
    End Function
    Private Shared Function 按钮(文本 As String, Optional accent As Boolean = False) As LakeUI.ModernButton
        Return New LakeUI.ModernButton With {.Text = 文本, .AutoSize = False, .Size = New Size(100, 32), .BackColor = Color.Transparent,
            .BackColor1 = If(accent, Color.OliveDrab, 表面色), .BorderColor = 表面色, .BorderSize = 0, .BorderRadius = 5,
            .HoverBackColor1 = Color.FromArgb(40, 220, 220, 220), .PressedBackColor1 = Color.FromArgb(80, 220, 220, 220),
            .ForeColor = 正文色, .Margin = New Padding(3, 1, 3, 1)}
    End Function
    Private Shared Function 标签(文字 As String) As LakeUI.HtmlColorLabel
        Return New LakeUI.HtmlColorLabel With {.Text = 文字, .AutoSize = True, .ForeColor = 次字色, .Margin = New Padding(5, 9, 2, 3), .TextAlign = LakeUI.HtmlColorLabel.TextAlignEnum.MiddleLeft}
    End Function
    Private Shared Function 分组标题(文字 As String) As LakeUI.HtmlColorLabel
        Return New LakeUI.HtmlColorLabel With {.Text = 文字, .Dock = DockStyle.Fill, .Height = 26, .AutoSize = False, .ForeColor = 声航界面主题.强调,
            .BackColor = 表面色, .Font = 分组标题字体,
            .TextAlign = LakeUI.HtmlColorLabel.TextAlignEnum.MiddleLeft, .Padding = New Padding(8, 0, 0, 0), .Margin = New Padding(0, 2, 0, 2)}
    End Function

    Friend Sub New(Optional 当前文件 As Func(Of String) = Nothing, Optional 跳转 As Action(Of Double) = Nothing)
        绑定播放(当前文件, 跳转)
        BackColor = 背景色
        BackColor1 = 背景色
        BorderSize = 0
        Dock = DockStyle.Fill
        Dim 表 As New TableLayoutPanel With {.Dock = DockStyle.Fill, .ColumnCount = 1, .RowCount = 9, .Padding = New Padding(12), .BackColor = 背景色, .AutoScroll = True}
        表.ColumnStyles.Add(New ColumnStyle(SizeType.Percent, 100))
        For Each 高 As Integer In {30, 0, 26, 30, 0, 0, 48, 30, -1}
            表.RowStyles.Add(New RowStyle(If(高 < 0, SizeType.Percent, If(高 = 0, SizeType.AutoSize, SizeType.Absolute)), If(高 < 0, 100, 高)))
        Next
        Dim 当前 = 按钮("当前文件"), 浏览 = 按钮("选择文件")
        参数区.Controls.AddRange(New Control() {当前, 浏览, 轨道})
        Dim 区间 As New FlowLayoutPanel With {.Dock = DockStyle.Fill, .AutoSize = True, .WrapContents = True, .BackColor = 表面色,
            .Padding = New Padding(6), .Margin = New Padding(0, 3, 0, 3)}
        区间.Controls.AddRange(New Control() {标签("起点 s"), 起点, 标签("终点 s（0 到末尾）"), 终点, 标签("真峰 dBTP"), 真峰, 标签("瞬时 LUFS"), 瞬时})
        Dim 操作 As New FlowLayoutPanel With {.Dock = DockStyle.Fill, .AutoSize = True, .WrapContents = True, .BackColor = 表面色,
            .Padding = New Padding(6), .Margin = New Padding(0, 3, 0, 3)}
        操作.Controls.AddRange(New Control() {标签("静音 dBFS"), 静音, 标签("持续 s"), 持续, 扫描, 停止, 保存})
        清单.MinimumSize = New Size(0, 90)
        表.Controls.Add(分组标题("媒体来源"), 0, 0)
        表.Controls.Add(参数区, 0, 1)
        表.Controls.Add(文件名, 0, 2)
        表.Controls.Add(分组标题("检查范围与阈值"), 0, 3)
        表.Controls.Add(区间, 0, 4)
        表.Controls.Add(操作, 0, 5)
        表.Controls.Add(状态, 0, 6)
        表.Controls.Add(分组标题("报告线索 · 双击跳转至事件前 2 秒"), 0, 7)
        表.Controls.Add(清单, 0, 8)
        Controls.Add(表)
        文件名.Text = "节目检查 · 先选择本地文件或读取当前文件"
        状态.Text = "仅检查源音轨，不占用播放设备。静音及负相关仅作线索；双击事件回到前 2 秒。"
        更新按钮()
        AddHandler 当前.Click, Sub() 选取(If(获取路径?.Invoke(), ""))
        AddHandler 浏览.Click, Sub()
                                  Using 对话框 As New OpenFileDialog With {.Title = "选择要检查的本地节目", .CheckFileExists = True}
                                      If 对话框.ShowDialog(Me) = DialogResult.OK Then 选取(对话框.FileName)
                                  End Using
                              End Sub
        AddHandler 扫描.Click, Sub() 运行(False)
        AddHandler 停止.Click, Sub() 取消扫描()
        AddHandler 保存.Click, Sub() 导出()
        AddHandler 清单.DoubleClick, Sub() 转到事件()
    End Sub

    Friend Sub 绑定播放(当前文件 As Func(Of String), 跳转 As Action(Of Double))
        获取路径 = 当前文件
        定位 = 跳转
    End Sub
    Friend Sub 取消扫描()
        任务源?.Cancel()
    End Sub
    Protected Overrides Sub Dispose(disposing As Boolean)
        If disposing Then 取消扫描()
        MyBase.Dispose(disposing)
    End Sub
    Private Sub 更新按钮()
        参数区.Enabled = 任务源 Is Nothing
        扫描.Enabled = 任务源 Is Nothing AndAlso 来源.Count > 0
        停止.Enabled = 任务源 IsNot Nothing
        保存.Enabled = 任务源 Is Nothing AndAlso 结果 IsNot Nothing
        For Each 项 In {起点, 终点, 真峰, 静音, 持续, 瞬时}
            项.Enabled = 任务源 Is Nothing
        Next
    End Sub
    Private Sub 选取(路径 As String)
        If 任务源 IsNot Nothing Then Return
        If String.IsNullOrWhiteSpace(路径) Then
            状态.Text = "当前没有可重开的本地文件。"
            Return
        End If
        本地路径 = 路径
        文件名.Text = 路径
        来源.Clear()
        轨道.Items.Clear()
        运行(True)
    End Sub

    Private Async Sub 运行(探测 As Boolean)
        If 任务源 IsNot Nothing Then Return
        If Not 探测 AndAlso (轨道.SelectedIndex < 0 OrElse 轨道.SelectedIndex >= 来源.Count) Then Return
        Dim 选中来源 As 检查来源 = If(探测, Nothing, 来源(轨道.SelectedIndex))
        If Not 探测 AndAlso 终点.Value <> 0 AndAlso 终点.Value <= 起点.Value Then
            状态.Text = "终点须大于起点，或填 0 到文件末尾。"
            Return
        End If
        Dim 源 As New CancellationTokenSource()
        任务源 = 源
        结果 = Nothing
        清单.Items.Clear()
        更新按钮()
        状态.Text = If(探测, "正在读取音轨 / Presentation…", "正在打开文件…")
        Try
            Dim 工作 As New 作业 With {.探测 = 探测, .令牌 = 源.Token, .反馈 = New Progress(Of String)(Sub(文)
                If Not IsDisposed AndAlso 任务源 Is 源 Then 状态.Text = 文
            End Sub)}
            With 工作.报告
                .文件 = 本地路径
                If Not 探测 Then
                    .字节 = 探测结果.字节
                    .修改时间UTC = 探测结果.修改时间UTC
                End If
                .流索引 = If(选中来源 Is Nothing, -1, 选中来源.流索引)
                .PresentationID = If(选中来源 Is Nothing, Nothing, 选中来源.PresentationID)
                .来源名称 = If(选中来源 Is Nothing, "", 选中来源.名称)
                .请求起点秒 = If(探测, 0.0, CDbl(起点.Value))
                .请求终点秒或零至末尾 = If(探测, 0.0, CDbl(终点.Value))
                .真峰阈值 = CDbl(真峰.Value)
                .静音阈值 = CDbl(静音.Value)
                .静音持续秒 = CDbl(持续.Value)
                .瞬时阈值 = CDbl(瞬时.Value)
            End With
            Await Task.Run(AddressOf 工作.执行, 源.Token)
            源.Token.ThrowIfCancellationRequested()
            If IsDisposed OrElse Disposing Then Return
            If 探测 Then
                探测结果 = 工作.报告
                来源.AddRange(工作.来源)
                For Each 项 In 工作.来源
                    轨道.Items.Add(项.名称)
                Next
                If 轨道.Items.Count > 0 Then 轨道.SelectedIndex = 0
                状态.Text = If(来源.Count = 0, "文件没有可检查的音轨或完整 IAMF Presentation。", "选择音轨或完整 Presentation 与区间。IAMF 测点为含作者增益的 Programme 7.1.4；仅作目标参考。")
            Else
                结果 = 工作.报告
                Dim 行 As New List(Of String)()
                For Each 项 In 结果.事件
                    行.Add(项.ToString())
                Next
                If 行.Count > 0 Then 清单.Items.AddRange(行)
                With 结果
                    Dim 综合 = If(.综合LUFS.HasValue, .综合LUFS.GetValueOrDefault().ToString("F1"), "—")
                    Dim 范围 = If(.范围LU.HasValue, .范围LU.GetValueOrDefault().ToString("F1"), "—")
                    Dim 来源标题 = If(.PresentationID.HasValue, $"Presentation {.PresentationID.GetValueOrDefault()}", $"音轨 #{.流索引}")
                    状态.Text = $"{来源标题} · {.布局} · {.有效时长秒:F3} s · I {综合} LUFS · LRA {范围} LU · TP {.最大真峰DBTP:F2} dBTP · 样峰 {.最大样峰DBFS:F2} dBFS" & vbCrLf &
                        $"{行.Count} 条线索 · {.时间依据} · 双击回到前 2 秒" & If(.忽略事件数 > 0, $" · 已截断 {.忽略事件数} 条", "") &
                        If(.请求终点秒或零至末尾 > .结束秒 + 0.001, " · 终点超出音轨", "")
                End With
            End If
        Catch ex As OperationCanceledException
            If Not IsDisposed Then 状态.Text = "已取消，未生成报告。"
        Catch ex As EntryPointNotFoundException
            If Not IsDisposed Then 状态.Text = "当前内核未提供节目检查，请更新配套内核。"
        Catch ex As Exception
            If Not IsDisposed Then 状态.Text = ex.Message
        Finally
            任务源 = Nothing
            源.Dispose()
            If Not IsDisposed AndAlso Not Disposing Then 更新按钮()
        End Try
    End Sub

    Private Sub 转到事件()
        Dim i = 清单.SelectedIndex
        If 结果 Is Nothing OrElse i < 0 OrElse i >= 结果.事件.Count Then Return
        Try
            If 定位 Is Nothing OrElse Not String.Equals(获取路径?.Invoke(), 结果.文件, StringComparison.OrdinalIgnoreCase) Then
                状态.Text = "请先在播放器打开同一文件，再双击事件。"
                Return
            End If
            Dim 文件 As New FileInfo(结果.文件)
            If 文件.Length <> 结果.字节 OrElse 文件.LastWriteTimeUtc <> 结果.修改时间UTC Then Throw New IOException("源文件已变更，请重新扫描。")
            定位.Invoke(Math.Max(0, 结果.事件(i).开始秒 - 2))
        Catch ex As Exception
            状态.Text = ex.Message
        End Try
    End Sub

    Private Shared Function 生成表格(报告 As 检查报告) As String
        Dim 文 As New StringBuilder("文件,流,PresentationID,Programme参考版本,作者增益协议,起点秒,终点秒,类别,声道,实测,阈值,单位,有效,测点,规则,忽略事件数" & vbCrLf)
        Dim 前缀 = """" & 报告.文件.Replace("""", """""") & """," & If(报告.PresentationID.HasValue, "", 报告.流索引.ToString(Globalization.CultureInfo.InvariantCulture)) & "," &
            If(报告.PresentationID.HasValue, 报告.PresentationID.GetValueOrDefault().ToString(Globalization.CultureInfo.InvariantCulture), "") & "," &
            If(报告.Programme参考版本.HasValue, 报告.Programme参考版本.GetValueOrDefault().ToString(Globalization.CultureInfo.InvariantCulture), "") & "," &
            If(报告.作者增益协议.HasValue, 报告.作者增益协议.GetValueOrDefault().ToString(Globalization.CultureInfo.InvariantCulture), "") & ","
        Dim 测点 = """" & 报告.测点.Replace("""", """""") & """"
        For Each 项 In 报告.事件
            文.Append(前缀).AppendLine(FormattableString.Invariant($"{项.开始秒:F6},{项.结束秒:F6},{项.类别},{项.声道},{项.实测:G9},{项.阈值:G9},{项.单位},{项.有效},{测点},QC-v1,{报告.忽略事件数}"))
        Next
        Return 文.ToString()
    End Function
    Private Sub 导出()
        If 结果 Is Nothing Then Return
        Using 对话框 As New SaveFileDialog With {.Filter = "完整报告 JSON|*.json|事件表 CSV|*.csv", .FileName = Path.GetFileNameWithoutExtension(结果.文件) & "-QC"}
            If 对话框.ShowDialog(Me) <> DialogResult.OK Then Return
            Try
                If String.Equals(对话框.FileName, 结果.文件, StringComparison.OrdinalIgnoreCase) Then Throw New IOException("不能覆盖源文件。")
                Dim 表格 = 对话框.FilterIndex = 2
                Dim 文 = If(表格, 生成表格(结果), JsonSerializer.Serialize(结果, New JsonSerializerOptions With {.WriteIndented = True, .IncludeFields = True}))
                File.WriteAllText(对话框.FileName, 文, New UTF8Encoding(表格))
            Catch ex As Exception
                状态.Text = "保存失败：" & ex.Message
            End Try
        End Using
    End Sub
End Class
