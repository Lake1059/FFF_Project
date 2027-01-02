Imports System.ComponentModel
Imports System.Drawing
Imports System.IO
Imports System.Linq
Imports System.Net
Imports System.Windows.Forms

''' <summary>FFmpeg 核心候选条目：软件同目录 / 系统变量 PATH / 用户自定义目录，统一在列表中展示与检测。</summary>
Friend NotInheritable Class FFmpeg核心候选项
    Public Property 目录 As String = ""
    Public Property 分组 As String = ""
    Public Property 占位 As Boolean = False
    Public Property 检测 As FFmpeg能力检测结果
    Public Property 检测中 As Boolean = False
End Class

''' <summary>LakeUI 列表未启用 ControlStyles.StandardDoubleClick 时 WinForms 不会派发双击事件，这里显式打开。</summary>
Friend NotInheritable Class FFmpeg核心列表
    Inherits LakeUI.UltraDetailListView

    Public Sub New()
        SetStyle(ControlStyles.StandardDoubleClick, True)
    End Sub
End Class

''' <summary>
''' 「FFmpeg 核心」设置页（参考 3FUI 的 FFmpeg 版本管理交互）：
''' 软件同目录、系统变量 PATH 与自定义目录都作为列表选项；右侧列显示能力检测概要；
''' 双击条目打开二级窗口查看 100 项编码格式详情；启动引导模式下由用户选择条目并主动绑定。
''' </summary>
Public Class Form设置_FFmpeg管理
    Inherits System.Windows.Forms.Form

    Private Const 分组同目录 As String = "软件同目录"
    Private Const 分组系统变量 As String = "系统变量"
    Private Const 分组自定义 As String = "自定义目录"

    Private ReadOnly 根面板 As New LakeUI.ModernPanel()
    Private ReadOnly 顶部 As New FlowLayoutPanel()
    Private ReadOnly 标题 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 启动提示标签 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 状态标签 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 工具栏 As New FlowLayoutPanel()
    Private ReadOnly 添加按钮 As New LakeUI.ModernButton()
    Private ReadOnly 使用按钮 As New LakeUI.ModernButton()
    Private ReadOnly 查看按钮 As New LakeUI.ModernButton()
    Private ReadOnly 移除按钮 As New LakeUI.ModernButton()
    Private ReadOnly 恢复自动按钮 As New LakeUI.ModernButton()
    Private WithEvents 列表 As New FFmpeg核心列表()
    Private WithEvents 列宽调整计时器 As New System.Windows.Forms.Timer With {.Interval = 80}
    Private 编码名称字体 As Font
    Private ReadOnly 候选项列表 As New List(Of FFmpeg核心候选项)()
    Private ReadOnly 检测缓存 As New Dictionary(Of String, FFmpeg能力检测结果)(StringComparer.OrdinalIgnoreCase)
    Private 页面代次 As Integer
    Private 正在执行操作 As Boolean
    Private 正在刷新列表 As Boolean
    Private 启动引导中 As Boolean
    Private 当前实际加载目录 As String = ""
    Private 当前实际加载版本 As String = ""

    ''' <summary>启动引导模式下，核心绑定成功或恢复自动后触发；外壳关闭对话框并重试启动。</summary>
    Friend Event 启动引导完成 As EventHandler

    Private Shared ReadOnly 列名 As String() = {"核心版本 / 目录", "来源", "能力检测", "状态"}

    ''' <summary>测试可在初始化前关闭后台探测，避免非消息循环环境残留异步任务。</summary>
    <Browsable(False), DesignerSerializationVisibility(DesignerSerializationVisibility.Hidden)>
    Friend Property 自动检测 As Boolean = True

    Friend ReadOnly Property 列表项数 As Integer
        Get
            Return 列表.Items.Count
        End Get
    End Property

    Friend ReadOnly Property 当前绑定来源 As String
        Get
            Return FFmpeg核心管理.获取核心来源(设置.实例对象)
        End Get
    End Property

    Public Sub New()
        InitializeComponent()
        AddHandler 列表.FontChanged, AddressOf 列表字体变化
        更新编码名称字体()
        AddHandler 列表.Disposed, AddressOf 列表资源释放
    End Sub

    Private Sub InitializeComponent()
        SuspendLayout()
        AutoScaleDimensions = New SizeF(96F, 96F)
        AutoScaleMode = AutoScaleMode.Dpi
        BackColor = Color.FromArgb(CByte(24), CByte(24), CByte(24))
        ClientSize = New Size(608, 460)
        Font = New Font("Microsoft YaHei UI", 10.0F)
        ForeColor = Color.Silver
        Name = "Form设置_FFmpeg管理"
        Text = "FFmpeg 核心"

        根面板.BackColor = Color.Transparent
        根面板.BackColor1 = Color.FromArgb(CByte(24), CByte(24), CByte(24))
        根面板.BorderSize = 0
        根面板.Dock = DockStyle.Fill
        根面板.Padding = New Padding(20, 16, 20, 16)
        根面板.Name = "根面板"

        顶部.BackColor = Color.Transparent
        顶部.Dock = DockStyle.Top
        顶部.AutoSize = True
        顶部.AutoSizeMode = AutoSizeMode.GrowAndShrink
        顶部.FlowDirection = FlowDirection.TopDown
        顶部.WrapContents = False
        顶部.Margin = New Padding(0)
        顶部.Padding = New Padding(0, 0, 0, 8)
        顶部.Name = "顶部"
        AddHandler 顶部.SizeChanged, AddressOf 顶部尺寸变化

        标题.AutoSize = False
        标题.BackColor = Color.Transparent
        标题.ForeColor = Color.FromArgb(CByte(120), CByte(255), CByte(255), CByte(255))
        标题.LineSpacing = 3
        标题.Height = 32
        标题.Margin = New Padding(0, 0, 0, 4)
        标题.Text = "<span style=""font-size:13; color:Silver"">FFmpeg 核心管理</span>   选择要使用的 FFmpeg 核心；能力检测结果见右侧，双击条目查看完整详情"

        启动提示标签.AutoSize = False
        启动提示标签.BackColor = Color.Transparent
        启动提示标签.ForeColor = Color.FromArgb(CByte(255), CByte(208), CByte(128))
        启动提示标签.LineSpacing = 2
        启动提示标签.Height = 96
        启动提示标签.Margin = New Padding(0, 0, 0, 4)
        启动提示标签.Visible = False

        状态标签.AutoSize = False
        状态标签.BackColor = Color.Transparent
        状态标签.ForeColor = Color.FromArgb(CByte(160), CByte(255), CByte(255), CByte(255))
        状态标签.LineSpacing = 2
        状态标签.Height = 68
        状态标签.Margin = New Padding(0, 0, 0, 2)

        工具栏.AutoSize = True
        工具栏.AutoSizeMode = AutoSizeMode.GrowAndShrink
        工具栏.BackColor = Color.Transparent
        工具栏.FlowDirection = FlowDirection.LeftToRight
        工具栏.WrapContents = False
        工具栏.Margin = New Padding(0, 0, 0, 4)
        工具栏.Padding = New Padding(0)
        工具栏.Name = "工具栏"

        配置按钮(添加按钮, "添加新 FFmpeg...", 145)
        AddHandler 添加按钮.Click, AddressOf 添加新目录_Click
        配置按钮(使用按钮, "使用所选核心", 130)
        AddHandler 使用按钮.Click, AddressOf 使用所选_Click
        配置按钮(查看按钮, "查看能力", 95)
        AddHandler 查看按钮.Click, AddressOf 查看能力_Click
        配置按钮(移除按钮, "移除", 70)
        AddHandler 移除按钮.Click, AddressOf 移除所选_Click
        配置按钮(恢复自动按钮, "恢复自动", 95)
        AddHandler 恢复自动按钮.Click, AddressOf 恢复自动_Click
        工具栏.Controls.Add(添加按钮)
        工具栏.Controls.Add(使用按钮)
        工具栏.Controls.Add(查看按钮)
        工具栏.Controls.Add(移除按钮)
        工具栏.Controls.Add(恢复自动按钮)

        顶部.Controls.Add(标题)
        顶部.Controls.Add(启动提示标签)
        顶部.Controls.Add(状态标签)
        顶部.Controls.Add(工具栏)

        列表.AllowColumnResize = False
        列表.AllowDragReorder = False
        列表.AnimationDuration = 300
        列表.BackColor = Color.Transparent
        列表.BackgroundColor = Color.Transparent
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
        AddHandler 列表.SelectedIndexChanged, AddressOf 列表选择变化
        AddHandler 列表.ItemDoubleClick, AddressOf 列表项双击
        For Each 列 In 列名
            Dim 列表列 As New LakeUI.UltraDetailListView.ListColumn(列) With {
                .AllowLabelEdit = False,
                .WordWrapHeightFixed = False
            }
            列表.Columns.Add(列表列)
        Next
        列表.Groups.Add(New LakeUI.UltraDetailListView.ListGroup(分组同目录, 分组同目录) With {.ForeColor = Color.Orange})
        列表.Groups.Add(New LakeUI.UltraDetailListView.ListGroup(分组系统变量, 分组系统变量) With {.ForeColor = Color.YellowGreen})
        列表.Groups.Add(New LakeUI.UltraDetailListView.ListGroup(分组自定义, 分组自定义) With {.ForeColor = Color.MediumSlateBlue})

        根面板.Controls.Add(列表)
        根面板.Controls.Add(顶部)
        Controls.Add(根面板)
        ResumeLayout(False)
        PerformLayout()
    End Sub

    Private Shared Sub 配置按钮(按钮 As LakeUI.ModernButton, 文本 As String, 宽度 As Integer)
        按钮.BackColor = Color.Transparent
        按钮.BackColor1 = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220))
        按钮.HoverBackColor1 = Color.FromArgb(CByte(60), CByte(220), CByte(220), CByte(220))
        按钮.PressedBackColor1 = Color.FromArgb(CByte(80), CByte(220), CByte(220), CByte(220))
        按钮.BorderRadius = 10
        按钮.BorderSize = 0
        按钮.Height = 32
        按钮.Width = 宽度
        按钮.Margin = New Padding(0, 0, 6, 0)
        按钮.Text = 文本
        按钮.ToolTipShowDelaySeconds = 1R
    End Sub

    Private Shared Function Html安全文本(文本 As String) As String
        Return WebUtility.HtmlEncode(If(文本, "")).Replace("&#183;", "·")
    End Function

    Private Shared Function 同目录(左 As String, 右 As String) As Boolean
        Return String.Equals(左, 右, StringComparison.OrdinalIgnoreCase)
    End Function

    Private Sub 顶部尺寸变化(sender As Object, e As EventArgs)
        Dim 宽 = Math.Max(240, 顶部.ClientSize.Width - 4)
        If 标题.Width <> 宽 Then 标题.Width = 宽
        If 启动提示标签.Width <> 宽 Then 启动提示标签.Width = 宽
        If 状态标签.Width <> 宽 Then 状态标签.Width = 宽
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
        刷新列表显示(当前选中目录(), 当前选中分组())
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
        ' LakeUI 的列宽按物理像素渲染；WinForms 的 ClientSize/边距属性在 DPI 缩放下是逻辑单位。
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
        Dim 首列预留 = CInt(280 * dpi)
        Dim 剩余 = Math.Max(0, 可用 - 首列预留)
        Dim 期望合计 = 0
        For i = 1 To 列名.Length - 1
            期望合计 += 宽(i)
        Next
        If 期望合计 > 剩余 AndAlso 期望合计 > 0 Then
            Dim 最小宽 = {0, CInt(104 * dpi), CInt(220 * dpi), CInt(130 * dpi)}
            Dim 可压缩 = 0
            For i = 1 To 列名.Length - 1
                宽(i) = Math.Max(最小宽(i), 宽(i))
                可压缩 += 宽(i)
            Next
            If 可压缩 > 剩余 AndAlso 可压缩 > 0 Then
                For i = 1 To 列名.Length - 1
                    宽(i) = Math.Max(最小宽(i), CInt(Math.Floor(宽(i) * 剩余 / CDbl(可压缩))))
                Next
            End If
        End If
        Dim 右侧合计 = 0
        For i = 1 To 列名.Length - 1
            右侧合计 += 宽(i)
        Next
        宽(0) = Math.Max(CInt(220 * dpi), 可用 - 右侧合计)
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

    ''' <summary>启动时核心缺失/未确认：在页面顶部显示原因，用户在下方列表选择选项并绑定。</summary>
    Friend Sub 开始启动引导(错误说明 As String)
        启动引导中 = True
        Dim 行列表 = 错误说明.Split(New String() {vbCrLf, vbLf}, StringSplitOptions.RemoveEmptyEntries).
            Select(Function(行) 行.Trim()).Where(Function(行) 行.Length > 0).ToList()
        Dim 摘要 = String.Join("<br>", 行列表.Select(Function(行) Html安全文本(行)))
        If 摘要.Length > 240 Then 摘要 = 摘要.Substring(0, 240) & "…"
        启动提示标签.Text = "<span style=""color:#FFD080"">启动时未能加载 FFmpeg 核心：</span>" & 摘要
        启动提示标签.Visible = True
    End Sub

    Private Sub 通知启动引导完成()
        If Not 启动引导中 Then Return
        启动引导中 = False
        RaiseEvent 启动引导完成(Me, EventArgs.Empty)
    End Sub

    ''' <summary>设置外壳每次打开本页时调用。</summary>
    Friend Sub 初始化页面()
        Dim 设置对象 = 设置.实例对象
        If 设置对象.FFmpeg自定义目录 Is Nothing Then 设置对象.FFmpeg自定义目录 = New List(Of String)()
        Dim 手动 = FFmpeg核心管理.规范目录(设置对象.FFmpeg手动目录)
        If 手动 <> "" AndAlso Not 设置对象.FFmpeg自定义目录.Any(Function(x) 同目录(FFmpeg核心管理.规范目录(x), 手动)) Then
            设置对象.FFmpeg自定义目录.Insert(0, 手动)
        End If
        重建候选项(保留缓存:=False)
    End Sub

    Private Shared Function 目录含有任一核心文件(目录 As String) As Boolean
        If String.IsNullOrWhiteSpace(目录) OrElse Not Directory.Exists(目录) Then Return False
        For Each 前缀 In FFmpeg核心管理.核心文件前缀
            If FFmpeg核心管理.枚举核心文件(目录, 前缀).Length > 0 Then Return True
        Next
        Return False
    End Function

    Private Function 构建候选项() As List(Of FFmpeg核心候选项)
        Dim 结果 As New List(Of FFmpeg核心候选项)()
        Dim 设置对象 = 设置.实例对象
        Dim 应用目录 = FFmpeg核心管理.规范目录(AppContext.BaseDirectory)
        Dim 已有 As New HashSet(Of String)(StringComparer.OrdinalIgnoreCase)
        If 应用目录 <> "" Then
            结果.Add(New FFmpeg核心候选项 With {.目录 = 应用目录, .分组 = 分组同目录})
            已有.Add(应用目录)
        End If

        Dim 自定义列表 As New List(Of String)()
        Dim 已见自定义 As New HashSet(Of String)(StringComparer.OrdinalIgnoreCase)
        If 设置对象.FFmpeg自定义目录 IsNot Nothing Then
            For Each 目录 In 设置对象.FFmpeg自定义目录
                Dim 规范 = FFmpeg核心管理.规范目录(目录)
                If 规范 <> "" AndAlso 已见自定义.Add(规范) Then 自定义列表.Add(规范)
            Next
        End If
        Dim 手动 = FFmpeg核心管理.规范目录(设置对象.FFmpeg手动目录)
        If 手动 <> "" AndAlso Not 已见自定义.Contains(手动) Then 自定义列表.Insert(0, 手动)

        Dim 系统行数 = 0
        For Each 目录 In FFmpeg核心管理.收集PATH候选目录()
            If 已有.Contains(目录) OrElse 已见自定义.Contains(目录) Then Continue For
            If Not 目录含有任一核心文件(目录) Then Continue For
            结果.Add(New FFmpeg核心候选项 With {.目录 = 目录, .分组 = 分组系统变量})
            已有.Add(目录)
            系统行数 += 1
        Next
        Dim 指定系统 = FFmpeg核心管理.规范目录(设置对象.FFmpeg系统变量目录)
        If 指定系统 <> "" AndAlso Not 已有.Contains(指定系统) AndAlso Not 已见自定义.Contains(指定系统) Then
            结果.Add(New FFmpeg核心候选项 With {.目录 = 指定系统, .分组 = 分组系统变量})
            已有.Add(指定系统)
            系统行数 += 1
        End If
        If 系统行数 = 0 Then
            结果.Add(New FFmpeg核心候选项 With {.目录 = "", .分组 = 分组系统变量, .占位 = True})
        End If

        For Each 目录 In 自定义列表
            结果.Add(New FFmpeg核心候选项 With {.目录 = 目录, .分组 = 分组自定义})
        Next
        Return 结果
    End Function

    Private Sub 预填已保存记录()
        Dim 记录 = 设置.实例对象.FFmpeg手动核心检测记录
        If 记录 Is Nothing OrElse 记录.项目 Is Nothing OrElse 记录.项目.Count <> FFmpeg编码能力表.全部.Count Then Return
        If Not String.IsNullOrEmpty(记录.错误) OrElse Not 记录.ABI匹配 Then Return
        Dim 记录目录 = FFmpeg核心管理.规范目录(记录.目录)
        If 记录目录 = "" Then Return
        Dim 指纹 = FFmpeg核心管理.计算目录指纹(记录目录)
        If Not String.IsNullOrEmpty(记录.指纹) AndAlso Not 同目录(记录.指纹, 指纹) Then Return
        Dim 命中 = 候选项列表.Where(Function(项) Not 项.占位 AndAlso 同目录(项.目录, 记录目录)).ToList()
        If 命中.Count = 0 Then Return
        记录.目录 = 记录目录
        If String.IsNullOrEmpty(记录.指纹) Then 记录.指纹 = 指纹
        For Each 项 In 命中
            项.检测 = 记录
            检测缓存(项.目录 & "|" & 指纹) = 记录
        Next
    End Sub

    Private Sub 重建候选项(保留缓存 As Boolean)
        Dim 原选中目录 = 当前选中目录()
        Dim 原选中分组 = 当前选中分组()
        页面代次 += 1
        If Not 保留缓存 Then 检测缓存.Clear()
        更新运行时缓存()
        候选项列表.Clear()
        候选项列表.AddRange(构建候选项())
        预填已保存记录()
        For Each 项 In 候选项列表
            If 项.占位 Then Continue For
            Dim 键 = 项.目录 & "|" & FFmpeg核心管理.计算目录指纹(项.目录)
            Dim 缓存项 As FFmpeg能力检测结果 = Nothing
            If 检测缓存.TryGetValue(键, 缓存项) Then 项.检测 = 缓存项
        Next
        Dim 目标项 As FFmpeg核心候选项 = Nothing
        If 原选中目录 <> "" Then 目标项 = 候选项列表.FirstOrDefault(Function(项) 同目录(项.目录, 原选中目录) AndAlso 项.分组 = 原选中分组)
        If 目标项 Is Nothing Then 目标项 = 默认选中项()
        刷新列表显示(If(目标项 IsNot Nothing, 目标项.目录, ""), If(目标项 IsNot Nothing, 目标项.分组, ""))
        更新状态标签()
        If 自动检测 Then 启动后台检测(页面代次)
        更新按钮状态()
    End Sub

    Private Function 默认选中项() As FFmpeg核心候选项
        Dim 设置对象 = 设置.实例对象
        Dim 来源 = FFmpeg核心管理.获取核心来源(设置对象)
        Select Case 来源
            Case FFmpeg核心管理.核心来源软件同目录
                Dim 项 = 候选项列表.FirstOrDefault(Function(x) x.分组 = 分组同目录)
                If 项 IsNot Nothing Then Return 项
            Case FFmpeg核心管理.核心来源系统变量
                Dim 指定 = FFmpeg核心管理.规范目录(设置对象.FFmpeg系统变量目录)
                If 指定 <> "" Then
                    Dim 项 = 候选项列表.FirstOrDefault(Function(x) x.分组 = 分组系统变量 AndAlso 同目录(x.目录, 指定))
                    If 项 IsNot Nothing Then Return 项
                End If
            Case FFmpeg核心管理.核心来源手动目录
                Dim 手动 = FFmpeg核心管理.规范目录(设置对象.FFmpeg手动目录)
                Dim 项 = 候选项列表.FirstOrDefault(Function(x) x.分组 = 分组自定义 AndAlso 同目录(x.目录, 手动))
                If 项 IsNot Nothing Then Return 项
        End Select
        If 当前实际加载目录 <> "" Then
            Dim 运行时项 = 候选项列表.FirstOrDefault(Function(x) Not x.占位 AndAlso 同目录(x.目录, 当前实际加载目录))
            If 运行时项 IsNot Nothing Then Return 运行时项
        End If
        Dim 可用项 = 候选项列表.FirstOrDefault(Function(x) Not x.占位 AndAlso x.检测 IsNot Nothing AndAlso
            String.IsNullOrEmpty(x.检测.错误) AndAlso x.检测.ABI匹配)
        If 可用项 IsNot Nothing Then Return 可用项
        Return 候选项列表.FirstOrDefault(Function(x) Not x.占位)
    End Function

    Private Sub 更新运行时缓存()
        当前实际加载目录 = ""
        当前实际加载版本 = ""
        If 启动引导中 Then Return
        Dim 运行时 = FFmpeg核心管理.读取当前运行时信息()
        If 运行时 IsNot Nothing Then
            当前实际加载目录 = FFmpeg核心管理.规范目录(运行时.目录)
            当前实际加载版本 = If(运行时.FFmpeg版本, "")
        End If
    End Sub

    Private Function 当前选中候选项() As FFmpeg核心候选项
        Return TryCast(列表.SelectedItem?.Tag, FFmpeg核心候选项)
    End Function

    Private Function 当前选中目录() As String
        Dim 项 = 当前选中候选项()
        Return If(项 Is Nothing, "", 项.目录)
    End Function

    Private Function 当前选中分组() As String
        Dim 项 = 当前选中候选项()
        Return If(项 Is Nothing, "", 项.分组)
    End Function

    Private Sub 列表选择变化(sender As Object, e As EventArgs)
        If 正在刷新列表 OrElse IsDisposed OrElse Disposing Then Return
        更新按钮状态()
    End Sub

    Private Sub 更新按钮状态()
        Dim 选中 = 当前选中候选项()
        Dim 有效选中 = 选中 IsNot Nothing AndAlso Not 选中.占位
        添加按钮.Enabled = Not 正在执行操作
        使用按钮.Enabled = Not 正在执行操作 AndAlso 有效选中
        查看按钮.Enabled = Not 正在执行操作 AndAlso 有效选中
        移除按钮.Enabled = Not 正在执行操作 AndAlso 有效选中 AndAlso 选中.分组 = 分组自定义
        恢复自动按钮.Enabled = Not 正在执行操作
    End Sub

    Private Shared Function 设置绑定目录() As String
        Dim 设置对象 = 设置.实例对象
        Select Case FFmpeg核心管理.获取核心来源(设置对象)
            Case FFmpeg核心管理.核心来源软件同目录
                Return FFmpeg核心管理.规范目录(AppContext.BaseDirectory)
            Case FFmpeg核心管理.核心来源系统变量
                Return FFmpeg核心管理.规范目录(设置对象.FFmpeg系统变量目录)
            Case FFmpeg核心管理.核心来源手动目录
                Return FFmpeg核心管理.规范目录(设置对象.FFmpeg手动目录)
            Case Else
                Return ""
        End Select
    End Function

    Private Shared Function 绑定描述() As String
        Dim 设置对象 = 设置.实例对象
        Select Case FFmpeg核心管理.获取核心来源(设置对象)
            Case FFmpeg核心管理.核心来源软件同目录
                Return $"软件同目录（{FFmpeg核心管理.规范目录(AppContext.BaseDirectory)}）"
            Case FFmpeg核心管理.核心来源系统变量
                Dim 指定 = FFmpeg核心管理.规范目录(设置对象.FFmpeg系统变量目录)
                Return If(指定 <> "", $"系统变量（{指定}）", "系统变量（PATH 首个可用）")
            Case FFmpeg核心管理.核心来源手动目录
                Return $"自定义目录（{FFmpeg核心管理.规范目录(设置对象.FFmpeg手动目录)}）"
            Case Else
                Return "默认自动（软件同目录 → 系统变量）"
        End Select
    End Function

    Private Function 是否已绑定项(项 As FFmpeg核心候选项) As Boolean
        If 项 Is Nothing OrElse 项.占位 Then Return False
        Dim 设置对象 = 设置.实例对象
        Select Case FFmpeg核心管理.获取核心来源(设置对象)
            Case FFmpeg核心管理.核心来源软件同目录
                Return 项.分组 = 分组同目录
            Case FFmpeg核心管理.核心来源系统变量
                Dim 指定 = FFmpeg核心管理.规范目录(设置对象.FFmpeg系统变量目录)
                Return 项.分组 = 分组系统变量 AndAlso 指定 <> "" AndAlso 同目录(项.目录, 指定)
            Case FFmpeg核心管理.核心来源手动目录
                Return 项.分组 = 分组自定义 AndAlso 同目录(项.目录, FFmpeg核心管理.规范目录(设置对象.FFmpeg手动目录))
            Case Else
                Return False
        End Select
    End Function

    Private Sub 更新状态标签()
        Dim 运行时文本 As String
        If 启动引导中 Then
            运行时文本 = "当前实际加载：尚未加载（等待选择 FFmpeg 核心）"
        ElseIf 当前实际加载目录 = "" Then
            运行时文本 = "当前实际加载：尚未加载或原生未提供运行时信息"
        Else
            运行时文本 = "当前实际加载：" & 当前实际加载目录
            If Not String.IsNullOrEmpty(当前实际加载版本) Then 运行时文本 &= "（" & 当前实际加载版本 & "）"
        End If
        Dim 绑定目录 = 设置绑定目录()
        Dim 需要重启 = Not 启动引导中 AndAlso 绑定目录 <> "" AndAlso 当前实际加载目录 <> "" AndAlso
            Not 同目录(绑定目录, 当前实际加载目录)
        Dim 重启提示 = If(需要重启, "<br><span style=""color:#FFD080"">设置已更改，重启 FFF.Player 后生效</span>", "")
        状态标签.Text = $"<span style=""font-size:11; color:Silver"">当前绑定：{Html安全文本(绑定描述())}</span><br>" &
            Html安全文本(运行时文本) & 重启提示
        状态标签.Height = If(需要重启, 88, 68)
    End Sub

    Private Shared Function 来源颜色(分组 As String) As Color
        Select Case 分组
            Case 分组同目录 : Return Color.Orange
            Case 分组系统变量 : Return Color.YellowGreen
            Case 分组自定义 : Return Color.MediumSlateBlue
            Case Else : Return Color.Silver
        End Select
    End Function

    Private Shared Function 简短文本(文本 As String, 最大长度 As Integer) As String
        Dim 值 = If(文本, "").Replace(vbCrLf, " ").Replace(vbLf, " ").Trim()
        If 值.Length > 最大长度 Then 值 = 值.Substring(0, 最大长度) & "…"
        Return 值
    End Function

    Private Shared Function 能力主文本(项 As FFmpeg核心候选项) As String
        If 项.占位 Then Return "不可用"
        If 项.检测中 Then Return "正在检测…"
        If 项.检测 Is Nothing Then Return "未检测"
        If Not String.IsNullOrEmpty(项.检测.错误) Then Return "检测失败"
        If Not 项.检测.ABI匹配 Then Return "ABI 不兼容"
        Return FFmpeg核心管理.检测概要(项.检测)
    End Function

    Private Function 创建能力格(项 As FFmpeg核心候选项) As LakeUI.UltraDetailListView.ListSubItem
        Dim 主色 As Color = Color.FromArgb(169, 176, 187)
        Dim 次文本 As String = ""
        Dim 次色 As Color = Color.FromArgb(150, 163, 180)
        Dim 主文本 As String
        If 项.占位 Then
            主文本 = "不可用"
            主色 = Color.FromArgb(255, 140, 130)
            次文本 = "系统变量 PATH 中未发现包含核心 DLL 的目录"
        ElseIf 项.检测中 Then
            主文本 = "正在检测…"
            主色 = Color.FromArgb(169, 176, 187)
        ElseIf 项.检测 Is Nothing Then
            主文本 = "未检测"
            主色 = Color.FromArgb(169, 176, 187)
            次文本 = "双击条目查看能力详情"
        ElseIf Not String.IsNullOrEmpty(项.检测.错误) Then
            主文本 = "检测失败"
            主色 = Color.FromArgb(255, 140, 130)
            次文本 = 简短文本(项.检测.错误, 42)
            次色 = 主色
        ElseIf Not 项.检测.ABI匹配 Then
            主文本 = "ABI 不兼容"
            主色 = Color.FromArgb(255, 140, 130)
            次文本 = "动态库主版本不匹配"
            次色 = 主色
        Else
            主文本 = FFmpeg核心管理.检测概要(项.检测)
            主色 = If(项.检测.完整, Color.LightGreen, Color.FromArgb(188, 218, 255))
            Dim 缺失 = 项.检测.获取缺失项()
            If 缺失.Count = 0 Then
                次文本 = $"全部 {FFmpeg编码能力表.全部.Count} 项编码均可用"
                次色 = Color.LightGreen
            Else
                Dim 缺失文本 = String.Join("、", 缺失.Take(8).Select(Function(x) x.名称))
                If 缺失.Count > 8 Then 缺失文本 &= $" 等 {缺失.Count} 项"
                次文本 = $"缺少 {缺失.Count} 项：{缺失文本}"
                次色 = Color.FromArgb(255, 190, 140)
            End If
        End If
        Return 创建分行子项(主文本, 主色, 次文本, 次色)
    End Function

    Private Function 状态信息(项 As FFmpeg核心候选项) As (文本 As String, 颜色 As Color)
        If 项.占位 Then Return ("不可用", Color.FromArgb(255, 140, 130))
        Dim 已绑定 = 是否已绑定项(项)
        If 已绑定 Then
            If Not 启动引导中 AndAlso 当前实际加载目录 <> "" AndAlso 同目录(当前实际加载目录, 项.目录) Then
                Return ("当前使用", Color.LightGreen)
            End If
            If Not 启动引导中 AndAlso 当前实际加载目录 <> "" Then
                Return ("已绑定（重启生效）", Color.Khaki)
            End If
            Return ("已绑定", Color.Khaki)
        End If
        If Not 启动引导中 AndAlso 当前实际加载目录 <> "" AndAlso 同目录(当前实际加载目录, 项.目录) Then
            Return ("当前加载", Color.LightGreen)
        End If
        If 项.检测中 Then Return ("检测中…", Color.FromArgb(169, 176, 187))
        If 项.检测 Is Nothing Then Return ("未检测", Color.FromArgb(169, 176, 187))
        If Not String.IsNullOrEmpty(项.检测.错误) OrElse Not 项.检测.ABI匹配 Then Return ("不可用", Color.FromArgb(255, 140, 130))
        If Not 项.检测.完整 Then Return ("可用（不完整）", Color.FromArgb(255, 190, 140))
        Return ("可用", Color.LightGreen)
    End Function

    Private Shared Function 创建分行子项(主文本 As String, 主色 As Color,
        次文本 As String, 次色 As Color) As LakeUI.UltraDetailListView.ListSubItem
        Dim 格 As New LakeUI.UltraDetailListView.ListSubItem(主文本, Nothing, 主色)
        If Not String.IsNullOrEmpty(次文本) Then
            格.ExtraLines.Add(New LakeUI.UltraDetailListView.TextLine(次文本, Nothing, 次色))
        End If
        Return 格
    End Function

    Private Sub 刷新列表显示(选中目录 As String, 选中分组 As String)
        If IsDisposed OrElse Disposing Then Return
        If 编码名称字体 Is Nothing Then 更新编码名称字体()
        正在刷新列表 = True
        Try
            列表.BeginUpdate()
            Try
                列表.Items.Clear()
                For Each 项 In 候选项列表
                    Dim 版本主文本 As String
                    Dim 版本主色 As Color
                    Dim 路径次文本 As String
                    Dim 路径次色 As Color = Color.FromArgb(161, 176, 195)
                    If 项.占位 Then
                        版本主文本 = "未找到 FFmpeg 核心"
                        版本主色 = Color.FromArgb(255, 140, 130)
                        路径次文本 = "系统变量 PATH 中未发现包含核心 DLL 的目录"
                        路径次色 = Color.FromArgb(150, 163, 180)
                    ElseIf 项.检测中 Then
                        版本主文本 = If(项.检测 IsNot Nothing AndAlso Not String.IsNullOrWhiteSpace(项.检测.FFmpeg版本), 项.检测.FFmpeg版本, "正在检测…")
                        版本主色 = Color.FromArgb(188, 218, 255)
                        路径次文本 = 项.目录
                    ElseIf 项.检测 IsNot Nothing AndAlso Not String.IsNullOrWhiteSpace(项.检测.FFmpeg版本) Then
                        版本主文本 = 项.检测.FFmpeg版本
                        版本主色 = If(String.IsNullOrEmpty(项.检测.错误) AndAlso 项.检测.ABI匹配, Color.FromArgb(188, 218, 255), Color.FromArgb(255, 180, 170))
                        路径次文本 = 项.目录
                    ElseIf 项.检测 IsNot Nothing AndAlso Not String.IsNullOrEmpty(项.检测.错误) Then
                        版本主文本 = "不可用"
                        版本主色 = Color.FromArgb(255, 140, 130)
                        路径次文本 = 项.目录
                    Else
                        版本主文本 = "未检测"
                        版本主色 = Color.FromArgb(205, 213, 224)
                        路径次文本 = 项.目录
                    End If
                    Dim 主格 = 创建分行子项(版本主文本, 版本主色, 路径次文本, 路径次色)
                    主格.Font = 编码名称字体
                    Dim 来源文本 = If(项.占位, 分组系统变量, 项.分组)
                    Dim 来源格 As New LakeUI.UltraDetailListView.ListSubItem(来源文本, Nothing, 来源颜色(项.分组))
                    Dim 能力格 = 创建能力格(项)
                    Dim 状态 = 状态信息(项)
                    Dim 状态格 As New LakeUI.UltraDetailListView.ListSubItem(状态.文本, Nothing, 状态.颜色)
                    Dim 行 As New LakeUI.UltraDetailListView.ListItem(主格, 来源格, 能力格, 状态格) With {
                        .GroupName = 项.分组,
                        .Tag = 项
                    }
                    列表.Items.Add(行)
                Next
                列表.RefreshItems()
                If 选中目录 <> "" Then
                    For Each 行 In 列表.Items
                        Dim 项 = TryCast(行.Tag, FFmpeg核心候选项)
                        If 项 IsNot Nothing AndAlso 同目录(项.目录, 选中目录) AndAlso 项.分组 = 选中分组 Then
                            行.Selected = True
                            Exit For
                        End If
                    Next
                End If
            Finally
                列表.EndUpdate()
            End Try
        Finally
            正在刷新列表 = False
        End Try
        请求调整列宽(Me, EventArgs.Empty)
        更新按钮状态()
    End Sub

    Friend Function 包含条目(目录 As String, Optional 分组 As String = "") As Boolean
        Dim 规范 = FFmpeg核心管理.规范目录(目录)
        Return 候选项列表.Any(Function(项) Not 项.占位 AndAlso 同目录(项.目录, 规范) AndAlso
            (分组 = "" OrElse 项.分组 = 分组))
    End Function

    Friend Function 条目能力文本(目录 As String) As String
        Dim 规范 = FFmpeg核心管理.规范目录(目录)
        Dim 项 = 候选项列表.FirstOrDefault(Function(x) Not x.占位 AndAlso 同目录(x.目录, 规范))
        If 项 Is Nothing Then Return ""
        Return 能力主文本(项)
    End Function

    Friend Function 条目状态文本(目录 As String) As String
        Dim 规范 = FFmpeg核心管理.规范目录(目录)
        Dim 项 = 候选项列表.FirstOrDefault(Function(x) Not x.占位 AndAlso 同目录(x.目录, 规范))
        If 项 Is Nothing Then Return ""
        Return 状态信息(项).文本
    End Function

    Private Shared Function 检测缓存键(项 As FFmpeg核心候选项) As String
        Return 项.目录 & "|" & FFmpeg核心管理.计算目录指纹(项.目录)
    End Function

    Private Async Sub 启动后台检测(代次 As Integer)
        Try
            For Each 项 In 候选项列表.ToList()
                If 代次 <> 页面代次 OrElse IsDisposed OrElse Disposing Then Return
                If 项.占位 OrElse 项.检测 IsNot Nothing OrElse 项.检测中 Then Continue For
                Await 检测候选项Async(项, 代次)
            Next
        Catch ex As Exception
            ' 后台检测异常不能导致设置页崩溃；结果由条目自身状态呈现。
        End Try
    End Sub

    Private Async Function 检测候选项Async(项 As FFmpeg核心候选项, 代次 As Integer) As Task
        If 项 Is Nothing OrElse 项.占位 OrElse 项.检测 IsNot Nothing OrElse 项.检测中 Then Return
        项.检测中 = True
        If 代次 = 页面代次 AndAlso Not IsDisposed AndAlso Not Disposing Then
            刷新列表显示(当前选中目录(), 当前选中分组())
        End If
        Try
            Dim 检测 As FFmpeg能力检测结果 = Await Task.Run(Function() FFmpeg核心管理.运行探针(项.目录, 全格式:=True))
            If IsDisposed OrElse Disposing OrElse 代次 <> 页面代次 Then Return
            检测.目录 = 项.目录
            If String.IsNullOrEmpty(检测.指纹) Then 检测.指纹 = FFmpeg核心管理.计算目录指纹(项.目录)
            项.检测 = 检测
            检测缓存(检测缓存键(项)) = 检测
        Catch ex As Exception
            If 代次 = 页面代次 AndAlso Not IsDisposed AndAlso Not Disposing Then
                项.检测 = New FFmpeg能力检测结果 With {.目录 = 项.目录, .错误 = "FFmpeg 核心检测失败：" & ex.Message}
            End If
        Finally
            项.检测中 = False
            If 代次 = 页面代次 AndAlso Not IsDisposed AndAlso Not Disposing Then
                刷新列表显示(当前选中目录(), 当前选中分组())
            End If
        End Try
    End Function

    Private Sub 列表项双击(sender As Object, e As LakeUI.UltraDetailListView.ListItemEventArgs)
        Dim 项 = TryCast(e.Item?.Tag, FFmpeg核心候选项)
        If 项 Is Nothing OrElse 项.占位 Then Return
        打开能力详情(项)
    End Sub

    Private Sub 查看能力_Click(sender As Object, e As EventArgs)
        Dim 项 = 当前选中候选项()
        If 项 Is Nothing OrElse 项.占位 Then
            MessageBox.Show(Me, "请先选择一个可用的 FFmpeg 核心条目。", "FFmpeg 核心", MessageBoxButtons.OK, MessageBoxIcon.Information)
            Return
        End If
        打开能力详情(项)
    End Sub

    Private Sub 打开能力详情(项 As FFmpeg核心候选项)
        If 项 Is Nothing OrElse 项.占位 OrElse IsDisposed OrElse Disposing Then Return
        Dim 版本 = If(项.检测 IsNot Nothing AndAlso Not String.IsNullOrWhiteSpace(项.检测.FFmpeg版本), 项.检测.FFmpeg版本, "")
        Dim 详情 As New FormFFmpeg能力详情(项.目录, 版本, 项.分组, 项.检测)
        Try
            Dim 所有 = Me.FindForm()
            If 所有 IsNot Nothing AndAlso 所有.IsHandleCreated Then
                详情.ShowDialog(所有)
            Else
                详情.ShowDialog()
            End If
            If IsDisposed OrElse Disposing Then Return
            If 详情.检测结果 IsNot Nothing Then
                项.检测 = 详情.检测结果
                项.检测.目录 = 项.目录
                If String.IsNullOrEmpty(项.检测.指纹) Then 项.检测.指纹 = FFmpeg核心管理.计算目录指纹(项.目录)
                检测缓存(检测缓存键(项)) = 项.检测
                刷新列表显示(项.目录, 项.分组)
            End If
        Finally
            详情.Dispose()
        End Try
    End Sub

    Private Sub 记住历史目录(目录 As String)
        Dim 规范 = FFmpeg核心管理.规范目录(目录)
        If 规范 = "" Then Return
        Dim 设置对象 = 设置.实例对象
        If 设置对象.FFmpeg自定义目录 Is Nothing Then 设置对象.FFmpeg自定义目录 = New List(Of String)()
        If Not 设置对象.FFmpeg自定义目录.Any(Function(x) 同目录(FFmpeg核心管理.规范目录(x), 规范)) Then
            设置对象.FFmpeg自定义目录.Insert(0, 规范)
        End If
    End Sub

    Private Sub 添加新目录_Click(sender As Object, e As EventArgs)
        If 正在执行操作 Then Return
        Using 对话框 As New FolderBrowserDialog()
            对话框.Description = "选择包含同一份 Shared FFmpeg 6 个核心 DLL 的目录"
            对话框.ShowNewFolderButton = False
            Dim 当前 = 设置绑定目录()
            If 当前 <> "" AndAlso Directory.Exists(当前) Then 对话框.SelectedPath = 当前
            Dim 所有者 = Me.FindForm()
            Dim 结果 = If(所有者 IsNot Nothing AndAlso 所有者.IsHandleCreated, 对话框.ShowDialog(所有者), 对话框.ShowDialog())
            If 结果 <> DialogResult.OK Then Return
            Dim 规范 = FFmpeg核心管理.规范目录(对话框.SelectedPath)
            If 规范 = "" OrElse Not Directory.Exists(规范) Then
                MessageBox.Show(Me, "FFmpeg 核心目录不存在：" & If(规范, 对话框.SelectedPath), "FFmpeg 核心", MessageBoxButtons.OK, MessageBoxIcon.Warning)
                Return
            End If
            记住历史目录(规范)
            设置.退出时保存设置()
            重建候选项(保留缓存:=True)
            刷新列表显示(规范, 分组自定义)
        End Using
    End Sub

    Private Async Sub 使用所选_Click(sender As Object, e As EventArgs)
        If 正在执行操作 Then Return
        Dim 项 = 当前选中候选项()
        If 项 Is Nothing Then
            MessageBox.Show(Me, "请先选择要使用的 FFmpeg 核心条目。", "FFmpeg 核心", MessageBoxButtons.OK, MessageBoxIcon.Information)
            Return
        End If
        If 项.占位 Then
            MessageBox.Show(Me, "系统变量 PATH 中没有可用的 FFmpeg 核心；请点击「添加新 FFmpeg...」选择目录，或选择软件同目录条目。", "FFmpeg 核心", MessageBoxButtons.OK, MessageBoxIcon.Information)
            Return
        End If
        Await 使用候选项Async(项)
    End Sub

    Private Async Function 使用候选项Async(项 As FFmpeg核心候选项) As Task
        If 项 Is Nothing OrElse 项.占位 Then Return
        正在执行操作 = True
        更新按钮状态()
        列表.Enabled = False
        Try
            If 项.分组 = 分组自定义 Then
                Await 绑定自定义核心Async(项)
            Else
                Await 绑定自动来源Async(项)
            End If
        Finally
            If Not IsDisposed AndAlso Not Disposing Then
                列表.Enabled = True
                正在执行操作 = False
                更新按钮状态()
            End If
        End Try
    End Function

    Private Async Function 绑定自动来源Async(项 As FFmpeg核心候选项) As Task
        If Not Directory.Exists(项.目录) OrElse Not FFmpeg核心管理.目录具有六件套(项.目录) Then
            Dim 缺失 = FFmpeg核心管理.缺失核心组件(项.目录)
            MessageBox.Show(Me, "该条目缺少 FFmpeg 核心组件，无法设为当前核心。" & vbCrLf &
                "缺少：" & String.Join("、", 缺失), "FFmpeg 核心", MessageBoxButtons.OK, MessageBoxIcon.Warning)
            Return
        End If
        项.检测中 = True
        刷新列表显示(项.目录, 项.分组)
        Dim 检测 As FFmpeg能力检测结果 = Nothing
        Try
            Dim 目标目录 = 项.目录
            检测 = Await Task.Run(Function() FFmpeg核心管理.运行探针(目标目录, 全格式:=True))
            If IsDisposed OrElse Disposing Then Return
            检测.目录 = 目标目录
            If String.IsNullOrEmpty(检测.指纹) Then 检测.指纹 = FFmpeg核心管理.计算目录指纹(目标目录)
        Finally
            项.检测中 = False
        End Try
        项.检测 = 检测
        检测缓存(检测缓存键(项)) = 检测
        刷新列表显示(项.目录, 项.分组)
        If Not String.IsNullOrEmpty(检测.错误) OrElse Not 检测.ABI匹配 Then
            Dim 原因 = If(String.IsNullOrEmpty(检测.错误), "FFmpeg 动态库主版本不匹配（ABI 不兼容）。", 检测.错误)
            MessageBox.Show(Me, "该 FFmpeg 核心无法使用：" & vbCrLf & 原因, "FFmpeg 核心", MessageBoxButtons.OK, MessageBoxIcon.Warning)
            Return
        End If
        Dim 设置对象 = 设置.实例对象
        If 项.分组 = 分组同目录 Then
            设置对象.FFmpeg核心来源 = FFmpeg核心管理.核心来源软件同目录
            设置对象.FFmpeg系统变量目录 = ""
        Else
            设置对象.FFmpeg核心来源 = FFmpeg核心管理.核心来源系统变量
            设置对象.FFmpeg系统变量目录 = 项.目录
        End If
        设置对象.FFmpeg手动目录 = ""
        设置对象.FFmpeg手动核心检测记录 = Nothing
        设置.退出时保存设置()
        更新运行时缓存()
        刷新列表显示(项.目录, 项.分组)
        更新状态标签()
        If 启动引导中 Then 通知启动引导完成()
    End Function

    Private Async Function 绑定自定义核心Async(项 As FFmpeg核心候选项) As Task
        If Not Directory.Exists(项.目录) Then
            MessageBox.Show(Me, "FFmpeg 核心目录不存在：" & 项.目录, "FFmpeg 核心", MessageBoxButtons.OK, MessageBoxIcon.Warning)
            Return
        End If
        项.检测中 = True
        刷新列表显示(项.目录, 项.分组)
        Dim 检测 As FFmpeg能力检测结果 = Nothing
        Dim 异常消息 As String = ""
        Try
            Dim 目标目录 = 项.目录
            检测 = Await Task.Run(Function() FFmpeg核心管理.运行探针(目标目录, 全格式:=True))
            If IsDisposed OrElse Disposing Then Return
            检测.目录 = 目标目录
            If String.IsNullOrEmpty(检测.指纹) Then 检测.指纹 = FFmpeg核心管理.计算目录指纹(目标目录)
        Catch ex As Exception
            异常消息 = ex.Message
        Finally
            项.检测中 = False
        End Try
        If 检测 Is Nothing Then
            检测 = New FFmpeg能力检测结果 With {.目录 = 项.目录, .错误 = "FFmpeg 核心检测失败：" & If(异常消息, "未知错误")}
        End If
        项.检测 = 检测
        检测缓存(检测缓存键(项)) = 检测
        刷新列表显示(项.目录, 项.分组)
        If Not String.IsNullOrEmpty(检测.错误) Then
            MessageBox.Show(Me, "FFmpeg 核心能力检测失败：" & vbCrLf & 检测.错误 & vbCrLf & vbCrLf &
                "该目录未绑定，仍保持之前的设置。", "FFmpeg 核心", MessageBoxButtons.OK, MessageBoxIcon.Warning)
            Return
        End If
        If Not 检测.ABI匹配 Then
            MessageBox.Show(Me, "FFmpeg 动态库主版本不匹配（ABI 不兼容），该目录未绑定。", "FFmpeg 核心",
                MessageBoxButtons.OK, MessageBoxIcon.Warning)
            Return
        End If
        ' 解码能力不完整不要求确认、不阻塞绑定；缺少的编码直接显示在条目右侧能力列与详情窗口。
        Dim 设置对象 = 设置.实例对象
        设置对象.FFmpeg核心来源 = FFmpeg核心管理.核心来源手动目录
        设置对象.FFmpeg手动目录 = 项.目录
        设置对象.FFmpeg系统变量目录 = ""
        设置对象.FFmpeg手动核心检测记录 = 检测
        设置.退出时保存设置()
        更新运行时缓存()
        刷新列表显示(项.目录, 项.分组)
        更新状态标签()
        If 启动引导中 Then 通知启动引导完成()
    End Function

    Private Sub 移除所选_Click(sender As Object, e As EventArgs)
        If 正在执行操作 Then Return
        Dim 项 = 当前选中候选项()
        If 项 Is Nothing OrElse 项.占位 OrElse 项.分组 <> 分组自定义 Then Return
        Dim 设置对象 = 设置.实例对象
        If 设置对象.FFmpeg自定义目录 IsNot Nothing Then
            设置对象.FFmpeg自定义目录.RemoveAll(Function(x) 同目录(FFmpeg核心管理.规范目录(x), 项.目录))
        End If
        If FFmpeg核心管理.获取核心来源(设置对象) = FFmpeg核心管理.核心来源手动目录 AndAlso
            同目录(FFmpeg核心管理.规范目录(设置对象.FFmpeg手动目录), 项.目录) Then
            设置对象.FFmpeg核心来源 = FFmpeg核心管理.核心来源默认
            设置对象.FFmpeg手动目录 = ""
            设置对象.FFmpeg手动核心检测记录 = Nothing
        End If
        设置.退出时保存设置()
        重建候选项(保留缓存:=True)
    End Sub

    Private Sub 恢复自动_Click(sender As Object, e As EventArgs)
        If 正在执行操作 Then Return
        Dim 设置对象 = 设置.实例对象
        设置对象.FFmpeg核心来源 = FFmpeg核心管理.核心来源默认
        设置对象.FFmpeg手动目录 = ""
        设置对象.FFmpeg系统变量目录 = ""
        设置对象.FFmpeg手动核心检测记录 = Nothing
        设置.退出时保存设置()
        重建候选项(保留缓存:=True)
        If 启动引导中 Then 通知启动引导完成()
    End Sub
End Class
