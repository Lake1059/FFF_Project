Imports System.ComponentModel

''' <summary>声航“渲染”页：低音管理、峰值限幅、双耳 HRTF。
''' 控件与设置页保持一致：ModernPanel 卡片、ExcellentTrackBar 滑块、
''' ModernCheckBox 开关、ModernButton 按钮、HtmlColorLabel 文本。
''' 只呈现内核能力位允许的项；提交走 SetSpatialRenderConfig，回读由窗口定时器同步。</summary>
Friend NotInheritable Class 声航渲染页
    Inherits LakeUI.ModernPanel

    Friend Event 配置提交(配置 As 声航渲染配置)

    Private Const 边距 As Integer = 24
    Private Const 卡片间距 As Integer = 12
    Private Const 行高 As Integer = 44

    Private NotInheritable Class 滑条行
        Public ReadOnly 名称 As LakeUI.HtmlColorLabel
        Public ReadOnly 条 As LakeUI.ExcellentTrackBar

        Public Sub New(名称 As LakeUI.HtmlColorLabel, 条 As LakeUI.ExcellentTrackBar)
            Me.名称 = 名称
            Me.条 = 条
        End Sub
    End Class

    Private NotInheritable Class 渲染卡
        Public ReadOnly 面板 As LakeUI.ModernPanel
        Public ReadOnly 标题 As LakeUI.HtmlColorLabel
        Public ReadOnly 说明 As LakeUI.HtmlColorLabel
        Public ReadOnly 开关 As LakeUI.ModernCheckBox
        Public ReadOnly 行 As New List(Of 滑条行)()
        Public 高度 As Integer

        Public Sub New(面板 As LakeUI.ModernPanel, 标题 As LakeUI.HtmlColorLabel,
                       说明 As LakeUI.HtmlColorLabel, 开关 As LakeUI.ModernCheckBox)
            Me.面板 = 面板
            Me.标题 = 标题
            Me.说明 = 说明
            Me.开关 = 开关
        End Sub
    End Class

    Private ReadOnly 标题字体 As New Font("Microsoft YaHei UI", 13.5F, FontStyle.Bold)
    Private ReadOnly 卡片标题字体 As New Font("Microsoft YaHei UI", 10.0F, FontStyle.Bold)
    Private ReadOnly 说明字体 As New Font("Microsoft YaHei UI", 8.5F)

    Private ReadOnly 页标题 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 页说明 As New LakeUI.HtmlColorLabel()
    Friend ReadOnly 端点标签 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 状态标签 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 提示标签 As New LakeUI.HtmlColorLabel()

    Private ReadOnly 卡片集合 As New List(Of 渲染卡)()
    Private ReadOnly 滑条集合 As New List(Of 滑条行)()

    Friend ReadOnly 低音开关 As New LakeUI.ModernCheckBox()
    Friend ReadOnly 低音分频 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 低音增益 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 限幅开关 As New LakeUI.ModernCheckBox()
    Friend ReadOnly 限幅阈值 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 限幅释放 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 头宽 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 耳高 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 双耳时差 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 亮度 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 交叉馈送 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 恢复默认 As New LakeUI.ModernButton()

    Private 正在同步 As Boolean
    Private 正在拖动 As Boolean
    Private 当前配置 As New 声航渲染配置()
    Private 当前能力 As 声航渲染能力

    Friend Sub New()
        BackColor = Color.Transparent
        BackColor1 = Color.FromArgb(14, 17, 22)
        BorderSize = 0
        ScrollBarMode = ScrollMode.Vertical
        ScrollBarWidth = 8
        VerticalScrollStep = 56
        ScrollBarTrackColor = Color.FromArgb(18, 220, 220, 220)
        ScrollBarThumbColor = Color.FromArgb(48, 220, 220, 220)
        ScrollBarThumbHoverColor = Color.FromArgb(90, 220, 220, 220)

        页标题.AutoSize = True
        页标题.BackColor = Color.Transparent
        页标题.Font = 标题字体
        页标题.ForeColor = Color.FromArgb(120, 235, 240)
        页标题.Text = "渲染"
        Controls.Add(页标题)

        页说明.AutoSize = True
        页说明.BackColor = Color.Transparent
        页说明.Font = 说明字体
        页说明.ForeColor = Color.FromArgb(140, 150, 162)
        页说明.Text = "统一空间引擎的后处理链。低音管理只对带 LFE 的渲染布局生效；" &
            "双耳参数只在耳机（双声道）端点上参与渲染。"
        Controls.Add(页说明)

        端点标签.AutoSize = True
        端点标签.BackColor = Color.Transparent
        端点标签.Font = 说明字体
        端点标签.ForeColor = Color.FromArgb(170, 180, 192)
        端点标签.Text = "端点：未连接"
        Controls.Add(端点标签)

        配置开关(低音开关, "启用低音管理", AddressOf 开关变更)
        Dim 低音卡 = 新建卡片("低音管理", "把各声道的低频分频到 LFE；扬声器与耳机链路共用。", 低音开关)
        添加滑条(低音卡, "分频频率 (Hz)", 低音分频, 20.0R, 200.0R, 1.0R, 0)
        添加滑条(低音卡, "LFE 送出 (dB)", 低音增益, -12.0R, 12.0R, 0.5R, 1)

        配置开关(限幅开关, "启用峰值限幅", AddressOf 开关变更)
        Dim 限幅卡 = 新建卡片("峰值限幅", "联动峰值检测，超过阈值时整帧压回；释放时间决定回升速度。", 限幅开关)
        添加滑条(限幅卡, "阈值 (dBFS)", 限幅阈值, -24.0R, 0.0R, 0.5R, 1)
        添加滑条(限幅卡, "释放 (ms)", 限幅释放, 20.0R, 500.0R, 10.0R, 0)

        Dim 双耳卡 = 新建卡片("双耳 HRTF",
            "参数化 HRTF：头宽与 ITD 缩放决定双耳时间差，亮度控制耳廓高频架。", Nothing)
        添加滑条(双耳卡, "头宽 (%)", 头宽, 50.0R, 200.0R, 5.0R, 0)
        添加滑条(双耳卡, "耳高", 耳高, -100.0R, 100.0R, 5.0R, 0)
        添加滑条(双耳卡, "ITD 缩放 (%)", 双耳时差, 50.0R, 200.0R, 5.0R, 0)
        添加滑条(双耳卡, "亮度 (dB)", 亮度, -12.0R, 12.0R, 0.5R, 1)
        添加滑条(双耳卡, "交叉馈送 (%)", 交叉馈送, 0.0R, 50.0R, 1.0R, 0)

        恢复默认.AutoSize = False
        恢复默认.Size = New Size(120, 34)
        恢复默认.BackColor = Color.Transparent
        恢复默认.BackColor1 = Color.FromArgb(40, 0, 0, 0)
        恢复默认.BorderColor = Color.FromArgb(40, 220, 220, 220)
        恢复默认.BorderRadius = 5
        恢复默认.ForeColor = Color.FromArgb(210, 220, 230)
        恢复默认.HoverBackColor1 = Color.FromArgb(20, 220, 220, 220)
        恢复默认.PressedBackColor1 = Color.FromArgb(40, 220, 220, 220)
        恢复默认.Text = "恢复默认"
        AddHandler 恢复默认.Click, Sub() 提交(New 声航渲染配置())
        Controls.Add(恢复默认)

        状态标签.AutoSize = True
        状态标签.BackColor = Color.Transparent
        状态标签.Font = 说明字体
        状态标签.ForeColor = Color.FromArgb(140, 150, 162)
        状态标签.Text = "等待内核渲染能力…"
        Controls.Add(状态标签)

        提示标签.AutoSize = True
        提示标签.BackColor = Color.Transparent
        提示标签.Font = 说明字体
        提示标签.ForeColor = Color.FromArgb(110, 120, 132)
        提示标签.Text = "房间校正与响度归一化需要测量 IR 与 EBU R128 节点，当前保持禁用。"
        Controls.Add(提示标签)

        AddHandler ClientSizeChanged, Sub() 重新布局()
        重新布局()
        同步(当前配置, Nothing)
    End Sub

    Private Sub 配置开关(开关 As LakeUI.ModernCheckBox, 文本 As String,
                          处理器 As EventHandler)
        开关.AutoSize = True
        开关.BackColor = Color.Transparent
        开关.BoxBorderRadius = 5
        开关.BoxBorderSize = 0
        开关.BoxCheckedBackColor = Color.OliveDrab
        开关.BoxUncheckedBackColor = Color.FromArgb(60, 220, 220, 220)
        开关.BoxInnerPadding = 7
        开关.BoxSize = 24
        开关.BoxTextSpacing = 10
        开关.ClickAnywhere = True
        开关.ForeColor = Color.FromArgb(210, 220, 230)
        开关.Text = 文本
        AddHandler 开关.CheckedChanged, 处理器
    End Sub

    Private Function 新建卡片(标题 As String, 说明 As String,
                               开关 As LakeUI.ModernCheckBox) As 渲染卡
        Dim 面板 As New LakeUI.ModernPanel With {
            .BackColor = Color.Transparent,
            .BackColor1 = Color.FromArgb(20, 24, 30),
            .BorderColor = Color.FromArgb(38, 46, 56),
            .BorderSize = 1,
            .BorderRadius = 12
        }
        Dim 标题标签 As New LakeUI.HtmlColorLabel With {
            .AutoSize = True,
            .BackColor = Color.Transparent,
            .Font = 卡片标题字体,
            .ForeColor = Color.FromArgb(222, 230, 238),
            .Text = 标题
        }
        面板.Controls.Add(标题标签)
        Dim 说明标签 As New LakeUI.HtmlColorLabel With {
            .AutoSize = True,
            .BackColor = Color.Transparent,
            .Font = 说明字体,
            .ForeColor = Color.FromArgb(138, 148, 160),
            .Text = 说明
        }
        面板.Controls.Add(说明标签)
        If 开关 IsNot Nothing Then 面板.Controls.Add(开关)

        Dim 卡 As New 渲染卡(面板, 标题标签, 说明标签, 开关)
        卡片集合.Add(卡)
        Controls.Add(面板)
        Return 卡
    End Function

    Private Sub 添加滑条(卡 As 渲染卡, 名称 As String, 条 As LakeUI.ExcellentTrackBar,
                          最小 As Double, 最大 As Double, 步长 As Double, 小数位 As Integer)
        条.BackColor = Color.Transparent
        条.Minimum = 最小
        条.Maximum = 最大
        条.SmallChange = 步长
        条.LargeChange = 步长 * 4.0R
        条.TrackColor = Color.FromArgb(120, 255, 255, 255)
        条.TrackFillColor = Color.Transparent
        条.TrackThickness = 6
        条.TrackRadius = 3
        条.ThumbColor = Color.OliveDrab
        条.ThumbBorderWidth = 0
        条.ThumbWidth = 38
        条.ThumbHeight = 28
        条.ThumbTextMode = LakeUI.ExcellentTrackBar.ThumbTextModeEnum.Value
        条.ThumbTextDecimalPlaces = 小数位
        条.ThumbTextColor = Color.White
        条.Font = New Font("Microsoft YaHei UI", 9.0F)
        AddHandler 条.ValueChanged, Sub() 滑条变化()
        AddHandler 条.MouseDown, Sub() 正在拖动 = True
        AddHandler 条.MouseUp, AddressOf 滑条提交
        AddHandler 条.KeyUp, AddressOf 滑条提交

        Dim 名称标签 As New LakeUI.HtmlColorLabel With {
            .AutoSize = False,
            .BackColor = Color.Transparent,
            .Font = New Font("Microsoft YaHei UI", 9.0F),
            .ForeColor = Color.FromArgb(200, 210, 220),
            .TextAlign = LakeUI.HtmlColorLabel.TextAlignEnum.MiddleLeft,
            .Text = 名称
        }
        卡.面板.Controls.Add(名称标签)
        卡.面板.Controls.Add(条)
        卡.行.Add(New 滑条行(名称标签, 条))
        滑条集合.Add(New 滑条行(名称标签, 条))
    End Sub

    Private Sub 滑条变化()
        If 正在同步 Then Return
        ' 数值文字由控件自己绘制；这里只刷新提交内容，松手才写内核。
    End Sub

    Private Sub 滑条提交(sender As Object, e As EventArgs)
        正在拖动 = False
        If 正在同步 Then Return
        提交(读取控件())
    End Sub

    Private Sub 开关变更(sender As Object, e As EventArgs)
        If 正在同步 Then Return
        提交(读取控件())
    End Sub

    Private Sub 提交(配置 As 声航渲染配置)
        当前配置 = 配置.复制()
        RaiseEvent 配置提交(当前配置.复制())
    End Sub

    Private Function 读取控件() As 声航渲染配置
        Return New 声航渲染配置 With {
            .主增益Db = 当前配置.主增益Db,
            .头宽缩放 = CSng(头宽.Value / 100.0R),
            .耳高 = CSng(耳高.Value / 100.0R),
            .双耳时差缩放 = CSng(双耳时差.Value / 100.0R),
            .亮度Db = CSng(亮度.Value),
            .交叉馈送 = CSng(交叉馈送.Value / 100.0R),
            .低音管理 = 低音开关.Checked,
            .低音分频Hz = CSng(低音分频.Value),
            .低音增益Db = CSng(低音增益.Value),
            .限幅 = 限幅开关.Checked,
            .限幅阈值Db = CSng(限幅阈值.Value),
            .限幅释放Ms = CSng(限幅释放.Value)
        }
    End Function

    ''' <summary>用内核回读同步控件；正在拖动时不覆盖用户手感。</summary>
    Friend Sub 同步(配置 As 声航渲染配置, 能力 As 声航渲染能力)
        If 配置 Is Nothing Then 配置 = New 声航渲染配置()
        当前能力 = 能力
        If 正在拖动 Then
            更新端点文案()
            Return
        End If
        当前配置 = 配置.复制()
        正在同步 = True
        Try
            低音开关.Checked = 配置.低音管理
            低音分频.Value = 钳制(配置.低音分频Hz, 低音分频)
            低音增益.Value = 钳制(配置.低音增益Db, 低音增益)
            限幅开关.Checked = 配置.限幅
            限幅阈值.Value = 钳制(配置.限幅阈值Db, 限幅阈值)
            限幅释放.Value = 钳制(配置.限幅释放Ms, 限幅释放)
            头宽.Value = 钳制(配置.头宽缩放 * 100.0F, 头宽)
            耳高.Value = 钳制(配置.耳高 * 100.0F, 耳高)
            双耳时差.Value = 钳制(配置.双耳时差缩放 * 100.0F, 双耳时差)
            亮度.Value = 钳制(配置.亮度Db, 亮度)
            交叉馈送.Value = 钳制(配置.交叉馈送 * 100.0F, 交叉馈送)
        Finally
            正在同步 = False
        End Try
        更新端点文案()
    End Sub

    Private Shared Function 钳制(值 As Single, 条 As LakeUI.ExcellentTrackBar) As Double
        Return Math.Clamp(CDbl(值), 条.Minimum, 条.Maximum)
    End Function

    ''' <summary>只刷新能力/端点文案，不动滑块数值（回读失败时使用）。</summary>
    Friend Sub 同步能力(能力 As 声航渲染能力)
        当前能力 = 能力
        更新端点文案()
    End Sub

    Private Sub 更新端点文案()
        Dim 引擎可用 = 当前能力 IsNot Nothing AndAlso 当前能力.可用
        Dim 可调 = 引擎可用 AndAlso (当前能力.低音管理 OrElse 当前能力.限幅 OrElse 当前能力.HRTF)
        恢复默认.Enabled = 可调
        If 当前能力 IsNot Nothing Then
            低音开关.Enabled = 引擎可用 AndAlso 当前能力.低音管理
            限幅开关.Enabled = 引擎可用 AndAlso 当前能力.限幅
        Else
            低音开关.Enabled = False
            限幅开关.Enabled = False
        End If
        For Each 行 In 滑条集合
            Dim 条 = 行.条
            Dim 是双耳 = 条 Is 头宽 OrElse 条 Is 耳高 OrElse 条 Is 双耳时差 OrElse
                条 Is 亮度 OrElse 条 Is 交叉馈送
            Dim 是低音 = 条 Is 低音分频 OrElse 条 Is 低音增益
            Dim 是限幅 = 条 Is 限幅阈值 OrElse 条 Is 限幅释放
            Dim 允许 = 引擎可用 AndAlso (If(是双耳, 当前能力.HRTF,
                If(是低音, 当前能力.低音管理, If(是限幅, 当前能力.限幅, False))))
            条.Enabled = 允许
            行.名称.Enabled = 允许
        Next

        If Not 引擎可用 Then
            端点标签.Text = "端点：当前内核不支持渲染参数"
            状态标签.Text = "旧内核没有渲染配置导出；本页只读。请更新 FFF.Native。"
            Return
        End If

        If 当前能力.耳机 Then
            端点标签.Text = "端点：耳机 / 双声道（双耳 HRTF 生效）"
        Else
            端点标签.Text = "端点：扬声器（双耳 HRTF 仅在耳机端点生效）"
        End If

        Dim 部分 As New List(Of String)
        If 当前能力.低音管理 Then 部分.Add("低音管理")
        If 当前能力.限幅 Then 部分.Add("峰值限幅")
        If 当前能力.HRTF Then 部分.Add("参数化 HRTF")
        状态标签.Text = $"引擎可用：{String.Join(" / ", 部分)}。"
    End Sub

    ''' <summary>卡片、行与文本都按当前宽度重新摆放；滚动由 ModernPanel 自己处理。</summary>
    Private Sub 重新布局()
        If 页标题 Is Nothing Then Return
        SuspendLayout()
        Try
            Dim 边 = 缩放(边距)
            Dim 宽 = Math.Max(缩放(560), ClientSize.Width - 边 * 2 - 缩放(8))
            Dim 行高像素 = 缩放(行高)
            页标题.Location = New Point(边, 缩放(18))
            页说明.Location = New Point(边, 缩放(52))
            页说明.MaximumSize = New Size(宽, 0)
            端点标签.Location = New Point(边, 缩放(96))
            恢复默认.Size = New Size(缩放(120), 缩放(34))
            恢复默认.Location = New Point(ClientSize.Width - 边 - 恢复默认.Width, 缩放(18))

            Dim y = 缩放(132)
            For Each 卡 In 卡片集合
                Dim 卡宽 = 宽
                Dim 首行 = 缩放(If(卡.开关 IsNot Nothing, 106, 74))
                卡.高度 = 首行 + 卡.行.Count * 行高像素 + 缩放(14)
                卡.面板.Location = New Point(边, y)
                卡.面板.Size = New Size(卡宽, 卡.高度)
                卡.面板.SuspendLayout()
                卡.标题.Location = New Point(缩放(18), 缩放(14))
                卡.说明.Location = New Point(缩放(18), 缩放(40))
                卡.说明.MaximumSize = New Size(卡宽 - 缩放(36), 0)
                If 卡.开关 IsNot Nothing Then 卡.开关.Location = New Point(缩放(18), 缩放(68))
                For i = 0 To 卡.行.Count - 1
                    Dim 行 = 卡.行(i)
                    Dim 行Y = 首行 + i * 行高像素
                    行.名称.Location = New Point(缩放(18), 行Y + 缩放(9))
                    行.名称.Size = New Size(缩放(150), 缩放(26))
                    行.条.Location = New Point(缩放(172), 行Y + 缩放(2))
                    行.条.Size = New Size(Math.Max(缩放(160), 卡宽 - 缩放(172) - 缩放(20)), 缩放(38))
                Next
                卡.面板.ResumeLayout(False)
                y += 卡.高度 + 缩放(卡片间距)
            Next

            状态标签.Location = New Point(边, y + 缩放(50))
            状态标签.MaximumSize = New Size(宽, 0)
            提示标签.Location = New Point(边, y + 缩放(78))
            提示标签.MaximumSize = New Size(宽, 0)
        Finally
            ResumeLayout(True)
        End Try
    End Sub

    Private ReadOnly Property 比例 As Single
        Get
            Return DeviceDpi / 96.0F
        End Get
    End Property

    Private Function 缩放(值 As Integer) As Integer
        Return CInt(Math.Round(值 * 比例))
    End Function

    <DesignerSerializationVisibility(DesignerSerializationVisibility.Hidden)>
    Friend ReadOnly Property 配置 As 声航渲染配置
        Get
            Return 当前配置.复制()
        End Get
    End Property

    Private 已释放字体 As Boolean
    Protected Overrides Sub Dispose(disposing As Boolean)
        If disposing AndAlso Not 已释放字体 Then
            已释放字体 = True
            标题字体.Dispose()
            卡片标题字体.Dispose()
            说明字体.Dispose()
        End If
        MyBase.Dispose(disposing)
    End Sub
End Class
