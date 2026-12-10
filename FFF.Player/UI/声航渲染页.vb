Imports System.ComponentModel

''' <summary>声航“渲染”页：低音管理、峰值限幅、双耳 HRTF。
''' 行高固定、宽度跟随窗口，避免嵌套自动布局在 DPI 下互相挤压。
''' 只呈现内核能力位允许的项；提交走 SetSpatialRenderConfig，回读由窗口定时器同步。</summary>
Friend NotInheritable Class 声航渲染页
    Inherits Panel

    Friend Event 配置提交(配置 As 声航渲染配置)

    Private NotInheritable Class 滑条行
        Public ReadOnly 组 As Panel
        Public ReadOnly 条 As TrackBar
        Public ReadOnly 值 As Label
        Public ReadOnly 格式化 As Func(Of Integer, String)

        Public Sub New(组 As Panel, 条 As TrackBar, 值 As Label,
                       格式化 As Func(Of Integer, String))
            Me.组 = 组
            Me.条 = 条
            Me.值 = 值
            Me.格式化 = 格式化
        End Sub
    End Class

    Private Const 行高 As Integer = 38
    Private Const 首个控件Y As Integer = 66

    Private ReadOnly 标题字体 As New Font("Microsoft YaHei UI", 14.0F, FontStyle.Bold)
    Private ReadOnly 分组标题字体 As New Font("Microsoft YaHei UI", 10.0F, FontStyle.Bold)
    Private ReadOnly 注释字体 As New Font("Microsoft YaHei UI", 8.5F)

    Private ReadOnly 滚动 As New Panel()
    Private ReadOnly 流 As New FlowLayoutPanel()
    Private ReadOnly 分组集合 As New List(Of Panel)()
    Private ReadOnly 滑条集合 As New List(Of 滑条行)()

    Private ReadOnly 页说明 As New Label()
    Private ReadOnly 提示标签 As New Label()
    Private ReadOnly 页标题 As New Label()

    Friend ReadOnly 低音开关 As New CheckBox()
    Friend ReadOnly 低音分频 As New TrackBar()
    Friend ReadOnly 低音增益 As New TrackBar()
    Friend ReadOnly 限幅开关 As New CheckBox()
    Friend ReadOnly 限幅阈值 As New TrackBar()
    Friend ReadOnly 限幅释放 As New TrackBar()
    Friend ReadOnly 头宽 As New TrackBar()
    Friend ReadOnly 耳高 As New TrackBar()
    Friend ReadOnly 双耳时差 As New TrackBar()
    Friend ReadOnly 亮度 As New TrackBar()
    Friend ReadOnly 交叉馈送 As New TrackBar()
    Friend ReadOnly 恢复默认 As New Button()
    Friend ReadOnly 状态标签 As New Label()
    Friend ReadOnly 端点标签 As New Label()

    Private ReadOnly 低音分频值 As New Label()
    Private ReadOnly 低音增益值 As New Label()
    Private ReadOnly 限幅阈值值 As New Label()
    Private ReadOnly 限幅释放值 As New Label()
    Private ReadOnly 头宽值 As New Label()
    Private ReadOnly 耳高值 As New Label()
    Private ReadOnly 双耳时差值 As New Label()
    Private ReadOnly 亮度值 As New Label()
    Private ReadOnly 交叉馈送值 As New Label()

    Private 正在同步 As Boolean
    Private 正在拖动 As Boolean
    Private 当前配置 As New 声航渲染配置()
    Private 当前能力 As 声航渲染能力

    Friend Sub New()
        BackColor = Color.FromArgb(14, 17, 22)
        ForeColor = Color.White
        DoubleBuffered = True

        滚动.Dock = DockStyle.Fill
        滚动.BackColor = BackColor
        Controls.Add(滚动)

        流.Dock = DockStyle.Fill
        流.FlowDirection = FlowDirection.TopDown
        流.WrapContents = False
        流.AutoScroll = True
        流.BackColor = BackColor
        流.Padding = New Padding(18, 16, 18, 20)
        滚动.Controls.Add(流)

        页标题.AutoSize = True
        页标题.Font = 标题字体
        页标题.ForeColor = Color.FromArgb(120, 235, 240)
        页标题.Margin = New Padding(0, 0, 0, 2)
        页标题.Text = "渲染"
        流.Controls.Add(页标题)

        页说明.AutoSize = True
        页说明.Font = 注释字体
        页说明.ForeColor = Color.FromArgb(150, 160, 172)
        页说明.Margin = New Padding(0, 0, 0, 8)
        页说明.MaximumSize = New Size(880, 0)
        页说明.Text = "统一空间引擎的后处理链。低音管理只对带 LFE 的渲染布局生效；" &
            "双耳参数只在耳机（双声道）端点上参与渲染。"
        流.Controls.Add(页说明)

        端点标签.AutoSize = True
        端点标签.Font = 注释字体
        端点标签.ForeColor = Color.FromArgb(170, 180, 192)
        端点标签.Margin = New Padding(0, 0, 0, 12)
        端点标签.Text = "端点：未连接"
        流.Controls.Add(端点标签)

        Dim 低音组 = 新建分组("低音管理", "把各声道的低频分频到 LFE；扬声器与耳机链路共用。", 3)
        低音开关.Text = "启用低音管理"
        低音开关.ForeColor = Color.White
        低音开关.AutoSize = True
        低音开关.Location = New Point(16, 首个控件Y)
        AddHandler 低音开关.CheckedChanged, AddressOf 开关变更
        低音组.Controls.Add(低音开关)
        添加滑条(低音组, 1, "分频频率", 低音分频, 低音分频值, 20, 200, 5,
            Function(值) $"{值} Hz")
        添加滑条(低音组, 2, "LFE 送出", 低音增益, 低音增益值, -120, 120, 10,
            Function(值) $"{值 / 10.0R:0.0} dB")

        Dim 限幅组 = 新建分组("峰值限幅", "联动峰值检测，超过阈值时整帧压回；释放时间决定回升速度。", 3)
        限幅开关.Text = "启用峰值限幅"
        限幅开关.ForeColor = Color.White
        限幅开关.AutoSize = True
        限幅开关.Location = New Point(16, 首个控件Y)
        AddHandler 限幅开关.CheckedChanged, AddressOf 开关变更
        限幅组.Controls.Add(限幅开关)
        添加滑条(限幅组, 1, "阈值", 限幅阈值, 限幅阈值值, -240, 0, 10,
            Function(值) $"{值 / 10.0R:0.0} dBFS")
        添加滑条(限幅组, 2, "释放", 限幅释放, 限幅释放值, 20, 500, 10,
            Function(值) $"{值} ms")

        Dim 双耳组 = 新建分组("双耳 HRTF", "参数化 HRTF：头宽与 ITD 缩放决定双耳时间差，亮度控制耳廓高频架。", 5)
        双耳组.Tag = "HRTF"
        添加滑条(双耳组, 0, "头宽", 头宽, 头宽值, 50, 200, 5,
            Function(值) $"{值}%")
        添加滑条(双耳组, 1, "耳高", 耳高, 耳高值, -100, 100, 5,
            Function(值) $"{值 / 100.0R:+0.00;-0.00;0.00}")
        添加滑条(双耳组, 2, "ITD 缩放", 双耳时差, 双耳时差值, 50, 200, 5,
            Function(值) $"{值}%")
        添加滑条(双耳组, 3, "亮度", 亮度, 亮度值, -120, 120, 10,
            Function(值) $"{值 / 10.0R:0.0} dB")
        添加滑条(双耳组, 4, "交叉馈送", 交叉馈送, 交叉馈送值, 0, 50, 5,
            Function(值) $"{值}%")

        恢复默认.Text = "恢复默认"
        恢复默认.AutoSize = False
        恢复默认.Size = New Size(110, 32)
        恢复默认.Margin = New Padding(0, 4, 0, 10)
        恢复默认.FlatStyle = FlatStyle.Flat
        恢复默认.FlatAppearance.BorderColor = Color.FromArgb(60, 72, 86)
        恢复默认.BackColor = Color.FromArgb(26, 31, 38)
        恢复默认.ForeColor = Color.FromArgb(200, 210, 220)
        AddHandler 恢复默认.Click, Sub() 提交(New 声航渲染配置())
        流.Controls.Add(恢复默认)

        状态标签.AutoSize = True
        状态标签.Font = 注释字体
        状态标签.ForeColor = Color.FromArgb(140, 150, 162)
        状态标签.Margin = New Padding(0, 4, 0, 0)
        状态标签.MaximumSize = New Size(880, 0)
        状态标签.Text = "等待内核渲染能力…"
        流.Controls.Add(状态标签)

        提示标签.AutoSize = True
        提示标签.Font = 注释字体
        提示标签.ForeColor = Color.FromArgb(110, 120, 132)
        提示标签.Margin = New Padding(0, 6, 0, 0)
        提示标签.MaximumSize = New Size(880, 0)
        提示标签.Text = "房间校正与响度归一化需要测量 IR 与 EBU R128 节点，当前保持禁用。"
        流.Controls.Add(提示标签)

        AddHandler 流.ClientSizeChanged, AddressOf 页面尺寸变化
        页面尺寸变化(Nothing, EventArgs.Empty)
        同步(当前配置, Nothing)
    End Sub

    Private Function 新建分组(标题 As String, 说明 As String, 行数 As Integer) As Panel
        Dim 面板 As New Panel With {
            .Width = 880,
            .Height = 首个控件Y + 行数 * 行高 + 10,
            .BackColor = Color.FromArgb(20, 24, 30),
            .Margin = New Padding(0, 0, 0, 12)
        }
        Dim 标题标签 As New Label With {
            .AutoSize = True,
            .Font = 分组标题字体,
            .ForeColor = Color.FromArgb(210, 220, 230),
            .Location = New Point(16, 10),
            .Text = 标题
        }
        面板.Controls.Add(标题标签)
        Dim 说明标签 As New Label With {
            .AutoSize = True,
            .Font = 注释字体,
            .ForeColor = Color.FromArgb(140, 150, 162),
            .Location = New Point(16, 36),
            .MaximumSize = New Size(840, 0),
            .Text = 说明
        }
        面板.Controls.Add(说明标签)

        分组集合.Add(面板)
        流.Controls.Add(面板)
        Return 面板
    End Function

    Private Sub 添加滑条(组 As Panel, 行 As Integer, 文本 As String, 条 As TrackBar,
                          值标签 As Label, 最小 As Integer, 最大 As Integer,
                          步长 As Integer, 格式化 As Func(Of Integer, String))
        Dim y = 首个控件Y + 行 * 行高
        Dim 名称 As New Label With {
            .AutoSize = False,
            .Size = New Size(150, 26),
            .Location = New Point(16, y + 5),
            .TextAlign = ContentAlignment.MiddleLeft,
            .ForeColor = Color.FromArgb(200, 210, 220),
            .Text = 文本
        }
        条.Minimum = 最小
        条.Maximum = 最大
        条.TickFrequency = Math.Max(1, 步长 * 5)
        条.SmallChange = 步长
        条.LargeChange = 步长 * 4
        条.AutoSize = False
        条.Height = 30
        条.Location = New Point(170, y + 2)
        条.Width = Math.Max(120, 组.Width - 170 - 110)
        条.Anchor = AnchorStyles.Left Or AnchorStyles.Top Or AnchorStyles.Right
        AddHandler 条.Scroll, Sub() 更新值标签(条, 值标签, 格式化)
        AddHandler 条.MouseDown, Sub() 正在拖动 = True
        AddHandler 条.MouseUp, AddressOf 滑条提交
        AddHandler 条.KeyUp, AddressOf 滑条提交

        值标签.AutoSize = False
        值标签.Size = New Size(88, 26)
        值标签.Location = New Point(组.Width - 104, y + 5)
        值标签.TextAlign = ContentAlignment.MiddleRight
        值标签.ForeColor = Color.FromArgb(160, 200, 210)
        值标签.Anchor = AnchorStyles.Top Or AnchorStyles.Right
        值标签.Text = 格式化(条.Value)

        组.Controls.Add(名称)
        组.Controls.Add(条)
        组.Controls.Add(值标签)
        滑条集合.Add(New 滑条行(组, 条, 值标签, 格式化))
        更新值标签(条, 值标签, 格式化)
    End Sub

    Private Sub 页面尺寸变化(sender As Object, e As EventArgs)
        If 流 Is Nothing Then Return
        Dim 可用宽 = Math.Max(600, 流.ClientSize.Width - 流.Padding.Horizontal - 8)
        For Each 组 In 分组集合
            组.Width = 可用宽
        Next
        页说明.MaximumSize = New Size(可用宽, 0)
        状态标签.MaximumSize = New Size(可用宽, 0)
        提示标签.MaximumSize = New Size(可用宽, 0)
    End Sub

    Private Shared Sub 更新值标签(条 As TrackBar, 标签 As Label, 格式化 As Func(Of Integer, String))
        标签.Text = 格式化(条.Value)
    End Sub

    Private Sub 开关变更(sender As Object, e As EventArgs)
        If 正在同步 Then Return
        提交(读取控件())
    End Sub

    Private Sub 滑条提交(sender As Object, e As EventArgs)
        正在拖动 = False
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
            .头宽缩放 = 头宽.Value / 100.0F,
            .耳高 = 耳高.Value / 100.0F,
            .双耳时差缩放 = 双耳时差.Value / 100.0F,
            .亮度Db = 亮度.Value / 10.0F,
            .交叉馈送 = 交叉馈送.Value / 100.0F,
            .低音管理 = 低音开关.Checked,
            .低音分频Hz = 低音分频.Value,
            .低音增益Db = 低音增益.Value / 10.0F,
            .限幅 = 限幅开关.Checked,
            .限幅阈值Db = 限幅阈值.Value / 10.0F,
            .限幅释放Ms = 限幅释放.Value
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
            低音分频.Value = Math.Clamp(CInt(Math.Round(配置.低音分频Hz)), 低音分频.Minimum, 低音分频.Maximum)
            低音增益.Value = Math.Clamp(CInt(Math.Round(配置.低音增益Db * 10.0F)),
                低音增益.Minimum, 低音增益.Maximum)
            限幅开关.Checked = 配置.限幅
            限幅阈值.Value = Math.Clamp(CInt(Math.Round(配置.限幅阈值Db * 10.0F)),
                限幅阈值.Minimum, 限幅阈值.Maximum)
            限幅释放.Value = Math.Clamp(CInt(Math.Round(配置.限幅释放Ms)),
                限幅释放.Minimum, 限幅释放.Maximum)
            头宽.Value = Math.Clamp(CInt(Math.Round(配置.头宽缩放 * 100.0F)),
                头宽.Minimum, 头宽.Maximum)
            耳高.Value = Math.Clamp(CInt(Math.Round(配置.耳高 * 100.0F)),
                耳高.Minimum, 耳高.Maximum)
            双耳时差.Value = Math.Clamp(CInt(Math.Round(配置.双耳时差缩放 * 100.0F)),
                双耳时差.Minimum, 双耳时差.Maximum)
            亮度.Value = Math.Clamp(CInt(Math.Round(配置.亮度Db * 10.0F)),
                亮度.Minimum, 亮度.Maximum)
            交叉馈送.Value = Math.Clamp(CInt(Math.Round(配置.交叉馈送 * 100.0F)),
                交叉馈送.Minimum, 交叉馈送.Maximum)
            ' Programmatic Value assignment does not raise Scroll; refresh the
            ' read-outs explicitly or the labels keep the construction defaults.
            For Each 行 In 滑条集合
                更新值标签(行.条, 行.值, 行.格式化)
            Next
        Finally
            正在同步 = False
        End Try
        更新端点文案()
    End Sub

    ''' <summary>只刷新能力/端点文案，不动滑块数值（回读失败时使用）。</summary>
    Friend Sub 同步能力(能力 As 声航渲染能力)
        当前能力 = 能力
        更新端点文案()
    End Sub

    Private Sub 更新端点文案()
        Dim 引擎可用 = 当前能力 IsNot Nothing AndAlso 当前能力.可用
        Dim 可调 = 引擎可用 AndAlso (当前能力.低音管理 OrElse 当前能力.限幅 OrElse 当前能力.HRTF)
        恢复默认.Enabled = 可调
        低音开关.Enabled = 引擎可用 AndAlso 当前能力.低音管理
        限幅开关.Enabled = 引擎可用 AndAlso 当前能力.限幅
        For Each 行 In 滑条集合
            Dim 是双耳 = 行.组 IsNot Nothing AndAlso String.Equals(行.组.Tag, "HRTF")
            Dim 是低音 = 行.条 Is 低音分频 OrElse 行.条 Is 低音增益
            Dim 是限幅 = 行.条 Is 限幅阈值 OrElse 行.条 Is 限幅释放
            Dim 允许 = 引擎可用 AndAlso (If(是双耳, 当前能力.HRTF,
                If(是低音, 当前能力.低音管理, If(是限幅, 当前能力.限幅, False))))
            行.条.Enabled = 允许
            行.值.Enabled = 允许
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
            分组标题字体.Dispose()
            注释字体.Dispose()
        End If
        MyBase.Dispose(disposing)
    End Sub
End Class
