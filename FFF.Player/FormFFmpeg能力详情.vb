Imports System.Drawing
Imports System.Linq
Imports System.Net
Imports System.Windows.Forms

''' <summary>「FFmpeg 能力检测详情」二级窗口：展示单个 FFmpeg 核心的 100 项编码格式解码能力。</summary>
Friend NotInheritable Class FormFFmpeg能力详情
    Inherits System.Windows.Forms.Form

    Private ReadOnly 根面板 As New LakeUI.ModernPanel()
    Private ReadOnly 顶部 As New FlowLayoutPanel()
    Private ReadOnly 标题 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 路径标签 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 摘要标签 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 缺失标签 As New LakeUI.HtmlColorLabel()
    Private WithEvents 列表 As New LakeUI.UltraDetailListView()
    Private ReadOnly 底部 As New FlowLayoutPanel()
    Private ReadOnly 重新检测按钮 As New LakeUI.ModernButton()
    Private ReadOnly 关闭按钮 As New LakeUI.ModernButton()
    Private WithEvents 列宽调整计时器 As New System.Windows.Forms.Timer With {.Interval = 80}

    Private ReadOnly _目录 As String
    Private _版本 As String
    Private ReadOnly _来源 As String
    Private _检测结果 As FFmpeg能力检测结果
    Private 编码名称字体 As Font
    Private 正在检测 As Boolean

    Private Shared ReadOnly 列名 As String() = {"编码格式", "类别", "状态", "解码器"}

    Friend ReadOnly Property 列表项数 As Integer
        Get
            Return 列表.Items.Count
        End Get
    End Property

    Friend ReadOnly Property 摘要文本 As String
        Get
            Return 摘要标签.Text
        End Get
    End Property

    Friend ReadOnly Property 检测结果 As FFmpeg能力检测结果
        Get
            Return _检测结果
        End Get
    End Property

    Friend Sub New(目录 As String, 版本 As String, 来源 As String, 初始检测 As FFmpeg能力检测结果)
        _目录 = If(目录, "")
        _版本 = If(版本, "")
        _来源 = If(来源, "")
        _检测结果 = 初始检测
        InitializeComponent()
        AddHandler 列表.FontChanged, AddressOf 列表字体变化
        更新编码名称字体()
        AddHandler 列表.Disposed, AddressOf 列表资源释放
        AddHandler Me.Load, AddressOf 窗口加载
        AddHandler Me.Shown, AddressOf 窗口显示
        刷新文本()
        刷新列表()
        If 初始检测 Is Nothing Then 路径标签.Text = "<span style=""color:Silver"">目录：</span>" & Html安全文本(_目录) & "<span style=""color:Silver"">　正在读取版本...</span>"
    End Sub

    Private Sub InitializeComponent()
        SuspendLayout()
        AutoScaleDimensions = New SizeF(96F, 96F)
        AutoScaleMode = AutoScaleMode.Dpi
        BackColor = Color.FromArgb(CByte(24), CByte(24), CByte(24))
        ClientSize = New Size(780, 585)
        Font = New Font("Microsoft YaHei UI", 10.0F)
        ForeColor = Color.Silver
        MaximizeBox = False
        MinimizeBox = False
        MinimumSize = New Size(640, 480)
        Name = "FormFFmpeg能力详情"
        StartPosition = FormStartPosition.CenterParent
        ShowInTaskbar = False
        Text = "FFmpeg 能力检测详情"

        根面板.BackColor = Color.FromArgb(CByte(24), CByte(24), CByte(24))
        根面板.BackColor1 = Color.FromArgb(CByte(24), CByte(24), CByte(24))
        根面板.BorderSize = 0
        根面板.Dock = DockStyle.Fill
        根面板.Padding = New Padding(20, 16, 20, 16)
        根面板.Name = "根面板"

        顶部.BackColor = Color.FromArgb(CByte(24), CByte(24), CByte(24))
        顶部.Dock = DockStyle.Top
        顶部.AutoSize = True
        顶部.AutoSizeMode = AutoSizeMode.GrowAndShrink
        顶部.FlowDirection = FlowDirection.TopDown
        顶部.WrapContents = False
        顶部.Margin = New Padding(0)
        顶部.Padding = New Padding(0, 0, 0, 6)
        顶部.Name = "顶部"
        AddHandler 顶部.SizeChanged, AddressOf 顶部尺寸变化

        标题.AutoSize = False
        标题.BackColor = Color.FromArgb(CByte(24), CByte(24), CByte(24))
        标题.ForeColor = Color.FromArgb(CByte(120), CByte(255), CByte(255), CByte(255))
        标题.LineSpacing = 3
        标题.Height = 28
        标题.Margin = New Padding(0, 0, 0, 2)
        标题.Text = "<span style=""font-size:13; color:Silver"">FFmpeg 能力检测详情</span>   按编码格式检测当前核心的解码能力（视频 / 音频 / 图片）"

        路径标签.AutoSize = False
        路径标签.BackColor = Color.FromArgb(CByte(24), CByte(24), CByte(24))
        路径标签.ForeColor = Color.FromArgb(CByte(200), CByte(210), CByte(225))
        路径标签.LineSpacing = 2
        路径标签.Height = 26
        路径标签.Margin = New Padding(0, 0, 0, 1)

        摘要标签.AutoSize = False
        摘要标签.BackColor = Color.FromArgb(CByte(24), CByte(24), CByte(24))
        摘要标签.ForeColor = Color.FromArgb(CByte(188), CByte(218), CByte(255))
        摘要标签.LineSpacing = 2
        摘要标签.Height = 26
        摘要标签.Margin = New Padding(0, 0, 0, 0)

        缺失标签.AutoSize = False
        缺失标签.BackColor = Color.FromArgb(CByte(24), CByte(24), CByte(24))
        缺失标签.ForeColor = Color.FromArgb(CByte(255), CByte(190), CByte(140))
        缺失标签.LineSpacing = 2
        缺失标签.Height = 26
        缺失标签.Margin = New Padding(0, 0, 0, 1)

        底部.BackColor = Color.FromArgb(CByte(24), CByte(24), CByte(24))
        底部.Dock = DockStyle.Bottom
        底部.FlowDirection = FlowDirection.LeftToRight
        底部.WrapContents = False
        底部.AutoSize = True
        底部.AutoSizeMode = AutoSizeMode.GrowAndShrink
        底部.Margin = New Padding(0)
        底部.Padding = New Padding(0, 10, 0, 0)
        底部.Name = "底部"

        配置按钮(重新检测按钮, "重新检测", 110)
        AddHandler 重新检测按钮.Click, AddressOf 重新检测_Click
        配置按钮(关闭按钮, "关闭", 90)
        AddHandler 关闭按钮.Click, Sub(sender As Object, e As EventArgs) Me.Close()
        底部.Controls.Add(重新检测按钮)
        底部.Controls.Add(关闭按钮)
        顶部.Controls.Add(标题)
        顶部.Controls.Add(路径标签)
        顶部.Controls.Add(摘要标签)
        顶部.Controls.Add(缺失标签)

        列表.AllowColumnResize = False
        列表.AllowDragReorder = False
        列表.AnimationDuration = 300
        列表.BackColor = Color.FromArgb(CByte(24), CByte(24), CByte(24))
        列表.BackgroundColor = Color.FromArgb(CByte(24), CByte(24), CByte(24))
        列表.BorderSize = 0
        列表.BottomLinesSpacing = 3
        列表.CheckBoxVisible = False
        列表.ContentPadding = New Padding(0)
        列表.Dock = DockStyle.Fill
        列表.DragSelectZoneRatio = 0.5F
        列表.GroupBackColor = Color.Transparent
        列表.GroupBorderColor = Color.FromArgb(CByte(80), CByte(220), CByte(220), CByte(220))
        列表.GroupForeColor = Color.Gainsboro
        列表.GroupHeight = 36
        列表.HeaderBackColor = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220))
        列表.HeaderBorderColor = Color.Empty
        列表.HeaderForeColor = Color.DarkGray
        列表.HeaderHeight = 36
        列表.HeaderVisible = True
        列表.ItemCornerRadius = 8
        列表.ItemPadding = New Padding(10)
        列表.ItemSelectedBackColor = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220))
        列表.Margin = New Padding(0)
        列表.MoreIndicatorColor = Color.FromArgb(CByte(120), CByte(220), CByte(220), CByte(220))
        列表.MultiSelect = False
        列表.ScrollBarThumbColor = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220))
        列表.ScrollBarThumbHoverColor = Color.FromArgb(CByte(120), CByte(220), CByte(220), CByte(220))
        列表.ScrollBarTrackColor = Color.FromArgb(CByte(20), CByte(220), CByte(220), CByte(220))
        列表.SelectionRectBorderColor = Color.FromArgb(CByte(80), CByte(220), CByte(220), CByte(220))
        列表.SelectionRectFillColor = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220))
        列表.WordWrap = True
        For Each 列 In 列名
            Dim 列表列 As New LakeUI.UltraDetailListView.ListColumn(列) With {
                .AllowLabelEdit = False,
                .WordWrapHeightFixed = False
            }
            列表.Columns.Add(列表列)
        Next
        For Each 分组 In FFmpeg编码能力表.全部分组
            列表.Groups.Add(New LakeUI.UltraDetailListView.ListGroup(分组.键, 分组.标题))
        Next

        根面板.Controls.Add(列表)
        根面板.Controls.Add(底部)
        根面板.Controls.Add(顶部)
        Controls.Add(根面板)
        ResumeLayout(False)
        PerformLayout()
    End Sub

    Private Shared Sub 配置按钮(按钮 As LakeUI.ModernButton, 文本 As String, 宽度 As Integer)
        按钮.BackColor = Color.FromArgb(CByte(24), CByte(24), CByte(24))
        按钮.BackColor1 = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220))
        按钮.HoverBackColor1 = Color.FromArgb(CByte(60), CByte(220), CByte(220), CByte(220))
        按钮.PressedBackColor1 = Color.FromArgb(CByte(80), CByte(220), CByte(220), CByte(220))
        按钮.BorderRadius = 10
        按钮.BorderSize = 0
        按钮.Height = 32
        按钮.Width = 宽度
        按钮.Margin = New Padding(0, 0, 6, 0)
        按钮.Text = 文本
    End Sub

    Private Shared Function Html安全文本(文本 As String) As String
        Return WebUtility.HtmlEncode(If(文本, "")).Replace("&#183;", "·")
    End Function

    Private Sub 窗口加载(sender As Object, e As EventArgs)
        If Not TopLevel Then Return
        Dim 主窗体 = Form1.当前主窗体
        If 主窗体 IsNot Nothing AndAlso Not 主窗体.IsDisposed Then
            主窗体.ThisIsYourWindow1.Attach(Me)
            Icon = 主窗体.Icon
        End If
    End Sub

    Private Sub 顶部尺寸变化(sender As Object, e As EventArgs)
        Dim 宽 = Math.Max(240, 顶部.ClientSize.Width - 4)
        If 标题.Width <> 宽 Then 标题.Width = 宽
        If 路径标签.Width <> 宽 Then 路径标签.Width = 宽
        If 摘要标签.Width <> 宽 Then 摘要标签.Width = 宽
        If 缺失标签.Width <> 宽 Then 缺失标签.Width = 宽
    End Sub

    Private Sub 窗口显示(sender As Object, e As EventArgs)
        If _检测结果 Is Nothing Then
            重新检测Async()
        Else
            刷新文本()
            刷新列表()
        End If
    End Sub

    Private Sub 重新检测_Click(sender As Object, e As EventArgs)
        If 正在检测 Then Return
        重新检测Async()
    End Sub

    Private Async Sub 重新检测Async()
        If 正在检测 Then Return
        If String.IsNullOrWhiteSpace(_目录) OrElse Not IO.Directory.Exists(_目录) Then
            Dim 失败 As New FFmpeg能力检测结果 With {.目录 = _目录, .错误 = "FFmpeg 核心目录不存在：" & If(_目录, "(空)")}
            应用检测结果(失败)
            Return
        End If
        正在检测 = True
        设置按钮可用(False)
        _检测结果 = Nothing
        摘要标签.Text = "<span style=""color:Silver"">检测结果：</span>正在检测 " & Html安全文本(_目录) & " ..."
        缺失标签.Text = ""
        刷新列表()
        Try
            Dim 新检测 = Await Task.Run(Function() FFmpeg核心管理.运行探针(_目录, 全格式:=True))
            If IsDisposed OrElse Disposing Then Return
            新检测.目录 = _目录
            应用检测结果(新检测)
        Catch ex As Exception
            If Not IsDisposed AndAlso Not Disposing Then
                应用检测结果(New FFmpeg能力检测结果 With {.目录 = _目录, .错误 = "FFmpeg 核心检测失败：" & ex.Message})
            End If
        Finally
            正在检测 = False
            If Not IsDisposed AndAlso Not Disposing Then 设置按钮可用(True)
        End Try
    End Sub

    Private Sub 设置按钮可用(启用 As Boolean)
        重新检测按钮.Enabled = 启用
        关闭按钮.Enabled = 启用
    End Sub

    Friend Sub 应用检测结果(新检测 As FFmpeg能力检测结果)
        _检测结果 = 新检测
        If 新检测 IsNot Nothing AndAlso Not String.IsNullOrWhiteSpace(新检测.FFmpeg版本) Then _版本 = 新检测.FFmpeg版本
        刷新文本()
        刷新列表()
    End Sub

    Private Sub 刷新文本()
        Dim 目录文本 = If(String.IsNullOrWhiteSpace(_目录), "(无)", _目录)
        Dim 版本文本 = If(String.IsNullOrWhiteSpace(_版本), "", "<span style=""color:Silver"">　版本：</span>" & Html安全文本(_版本))
        Dim 来源文本 = If(String.IsNullOrWhiteSpace(_来源), "", "<span style=""color:Silver"">　来源：</span>" & Html安全文本(_来源))
        路径标签.Text = "<span style=""color:Silver"">目录：</span>" & Html安全文本(目录文本) & 版本文本 & 来源文本
        If _检测结果 Is Nothing Then
            If Not 正在检测 Then 摘要标签.Text = "<span style=""color:Silver"">检测结果：</span>正在检测 ..."
            缺失标签.Text = ""
            Return
        End If
        If Not String.IsNullOrEmpty(_检测结果.错误) Then
            摘要标签.Text = "<span style=""color:#FF8C82"">检测失败：</span>" & Html安全文本(_检测结果.错误)
            缺失标签.Text = ""
            Return
        End If
        摘要标签.Text = "<span style=""color:Silver"">检测结果：</span>" &
            Html安全文本(FFmpeg核心管理.检测概要(_检测结果))
        If _检测结果.完整 Then
            缺失标签.Text = $"<span style=""color:LightGreen"">全部 {FFmpeg编码能力表.全部.Count} 项编码格式均可用</span>"
        Else
            Dim 缺失 = _检测结果.获取缺失项()
            Dim 缺失文本 = String.Join("、", 缺失.Take(8).Select(Function(项) 项.名称))
            If 缺失.Count > 8 Then 缺失文本 &= $" 等 {缺失.Count} 项"
            If 缺失文本 = "" Then 缺失文本 = "未知"
            缺失标签.Text = $"<span style=""color:#FFBE8C"">缺少 {缺失.Count} 项：{Html安全文本(缺失文本)}</span>"
        End If
    End Sub

    Private Sub 更新编码名称字体()
        Dim 正文字体 = 列表.Font
        Dim 新字体 As New Font(正文字体.FontFamily, 正文字体.SizeInPoints + 1.0F, FontStyle.Bold, GraphicsUnit.Point)
        Using 旧字体 = 编码名称字体
            编码名称字体 = 新字体
        End Using
    End Sub

    Private Sub 列表字体变化(sender As Object, e As EventArgs)
        If IsDisposed OrElse Disposing Then Return
        更新编码名称字体()
        刷新列表()
    End Sub

    Private Sub 列表资源释放(sender As Object, e As EventArgs)
        列宽调整计时器.Stop()
        列宽调整计时器.Dispose()
        If 编码名称字体 IsNot Nothing Then
            Dim 字体 = 编码名称字体
            编码名称字体 = Nothing
            字体.Dispose()
        End If
    End Sub

    Private Sub 请求调整列宽(sender As Object, e As EventArgs) Handles 列表.SizeChanged, 列表.FontChanged, 列表.DpiChangedAfterParent, 列表.VisibleChanged
        If IsDisposed OrElse Disposing Then Return
        列宽调整计时器.Stop()
        列宽调整计时器.Start()
    End Sub

    Private Sub 列宽调整计时器_Tick(sender As Object, e As EventArgs) Handles 列宽调整计时器.Tick
        列宽调整计时器.Stop()
        If 列表.Columns.Count <> 列名.Length Then Return
        Dim dpi = LakeUI.D3D_D2DInterop.GetCurrentDpiScale(列表)
        ' LakeUI 列宽按物理像素渲染，窗体 ClientSize 与边距属性是逻辑单位。
        Dim 可用逻辑 = 列表.ClientSize.Width - 列表.Padding.Horizontal - 列表.BorderSize * 2 - 列表.ScrollBarWidth - 12 - 18
        Dim 可用 = CInt(可用逻辑 * dpi)
        If 可用 <= 0 Then Return
        Dim 宽(列名.Length - 1) As Integer
        For i = 1 To 列名.Length - 1
            宽(i) = 测量列文本宽度(列名(i), dpi)
        Next
        For Each 项 In 列表.Items
            For i = 1 To 列名.Length - 1
                If i >= 项.SubItems.Count Then Continue For
                Dim 格 = 项.SubItems(i)
                If 格 Is Nothing Then Continue For
                宽(i) = Math.Max(宽(i), 测量列文本宽度(格.Text, dpi))
                For Each 行 In 格.ExtraLines
                    宽(i) = Math.Max(宽(i), 测量列文本宽度(行.Text, dpi))
                Next
            Next
        Next
        Dim 首列预留 = CInt(160 * dpi)
        Dim 剩余 = Math.Max(0, 可用 - 首列预留)
        Dim 期望合计 = 0
        For i = 1 To 列名.Length - 1
            期望合计 += 宽(i)
        Next
        If 期望合计 > 剩余 AndAlso 期望合计 > 0 Then
            For i = 1 To 列名.Length - 1
                宽(i) = Math.Max(CInt(44 * dpi), CInt(Math.Floor(宽(i) * 剩余 / CDbl(期望合计))))
            Next
        End If
        Dim 右侧合计 = 0
        For i = 1 To 列名.Length - 1
            右侧合计 += 宽(i)
        Next
        宽(0) = Math.Max(CInt(140 * dpi), Math.Min(CInt(330 * dpi), 可用 - 右侧合计))
        Dim 多余 = 可用 - (宽(0) + 右侧合计)
        If 多余 > 0 Then 宽(3) += 多余
        列表.BeginUpdate()
        Try
            For i = 0 To 列名.Length - 1
                If 列表.Columns(i).Width <> 宽(i) Then 列表.Columns(i).Width = 宽(i)
            Next
        Finally
            列表.EndUpdate()
        End Try
    End Sub

    Private Function 测量列文本宽度(text As String, dpi As Single) As Integer
        Return LakeUI.D3D_TextInterop.MeasureText(If(text, ""), 列表.Font, New Size(Integer.MaxValue, Integer.MaxValue),
            TextFormatFlags.NoPadding Or TextFormatFlags.SingleLine, dpi).Width + CInt(24 * dpi)
    End Function

    Private Shared Function 创建分行子项(主文本 As String, 主色 As Color,
        次文本 As String, 次色 As Color) As LakeUI.UltraDetailListView.ListSubItem
        Dim 格 As New LakeUI.UltraDetailListView.ListSubItem(主文本, Nothing, 主色)
        If Not String.IsNullOrEmpty(次文本) Then
            格.ExtraLines.Add(New LakeUI.UltraDetailListView.TextLine(次文本, Nothing, 次色))
        End If
        Return 格
    End Function

    Private Shared Function 分组颜色(分组键 As String) As Color
        Select Case 分组键
            Case "video.mpeg.main" : Return Color.FromArgb(188, 218, 255)
            Case "video.aom" : Return Color.FromArgb(150, 235, 235)
            Case "video.vp" : Return Color.FromArgb(215, 195, 255)
            Case "video.mpeg.legacy" : Return Color.FromArgb(255, 220, 150)
            Case "video.pro" : Return Color.FromArgb(255, 190, 150)
            Case "video.mjpeg" : Return Color.FromArgb(205, 210, 220)
            Case "video.proprietary" : Return Color.FromArgb(255, 175, 185)
            Case "audio.all" : Return Color.FromArgb(230, 215, 165)
            Case "image.modern" : Return Color.FromArgb(170, 240, 210)
            Case "image.jpeg" : Return Color.FromArgb(255, 215, 160)
            Case "image.png" : Return Color.FromArgb(160, 220, 255)
            Case "image.tiff" : Return Color.FromArgb(205, 198, 255)
            Case "image.hdr" : Return Color.FromArgb(255, 232, 155)
            Case "image.netpbm" : Return Color.FromArgb(165, 228, 225)
            Case "image.other" : Return Color.FromArgb(200, 208, 218)
            Case Else : Return Color.Silver
        End Select
    End Function

    Private Sub 刷新列表()
        If 编码名称字体 Is Nothing Then 更新编码名称字体()
        Dim 映射 As Dictionary(Of String, FFmpeg能力项结果) = Nothing
        Dim 可用结果 = _检测结果 IsNot Nothing AndAlso String.IsNullOrEmpty(_检测结果.错误) AndAlso
            _检测结果.项目 IsNot Nothing AndAlso _检测结果.项目.Count > 0
        If 可用结果 Then
            映射 = New Dictionary(Of String, FFmpeg能力项结果)(StringComparer.OrdinalIgnoreCase)
            For Each 项 In _检测结果.项目
                If Not String.IsNullOrEmpty(项.键) Then 映射(项.键) = 项
            Next
        End If
        列表.BeginUpdate()
        Try
            列表.Items.Clear()
            For Each 定义 In FFmpeg编码能力表.全部
                Dim 结果 As FFmpeg能力项结果 = Nothing
                If 映射 IsNot Nothing Then 映射.TryGetValue(定义.键, 结果)
                Dim 名称色 As Color
                Dim 状态文本 As String
                Dim 状态色 As Color
                Dim 解码器文本 As String
                Dim 解码器色 As Color
                If 结果 Is Nothing Then
                    名称色 = Color.FromArgb(205, 213, 224)
                    状态文本 = If(正在检测, "检测中", "未检测")
                    状态色 = Color.FromArgb(169, 176, 187)
                    解码器文本 = "—"
                    解码器色 = 状态色
                ElseIf 结果.支持 Then
                    名称色 = Color.FromArgb(188, 218, 255)
                    状态文本 = "可用"
                    状态色 = Color.LightGreen
                    解码器文本 = If(String.IsNullOrEmpty(结果.匹配解码器), "—", 结果.匹配解码器)
                    解码器色 = Color.FromArgb(188, 218, 255)
                Else
                    名称色 = Color.FromArgb(255, 180, 170)
                    状态文本 = "缺失"
                    状态色 = Color.FromArgb(255, 140, 130)
                    解码器文本 = "未注册"
                    解码器色 = 状态色
                End If
                Dim 候选文本 = "解码器：" & String.Join(" / ", 定义.解码器候选)
                Dim 名称格 = 创建分行子项(定义.名称, 名称色, 候选文本, Color.FromArgb(150, 163, 180))
                名称格.Font = 编码名称字体
                Dim 行 As New LakeUI.UltraDetailListView.ListItem(
                    名称格,
                    New LakeUI.UltraDetailListView.ListSubItem(定义.分组.简称, Nothing, 分组颜色(定义.分组.键)),
                    New LakeUI.UltraDetailListView.ListSubItem(状态文本, Nothing, 状态色),
                    New LakeUI.UltraDetailListView.ListSubItem(解码器文本, Nothing, 解码器色)) With {
                    .GroupName = 定义.分组.键,
                    .Tag = 定义.键
                }
                列表.Items.Add(行)
            Next
            列表.RefreshItems()
        Finally
            列表.EndUpdate()
        End Try
        请求调整列宽(Me, EventArgs.Empty)
    End Sub
End Class
