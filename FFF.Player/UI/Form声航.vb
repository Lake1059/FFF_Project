Imports System.ComponentModel
Imports System.Drawing.Drawing2D

''' <summary>声航二级窗口：只读舞台 + IAMF 元素增益。授权模块态只显示模块自报场景。</summary>
Friend NotInheritable Class Form声航
    Inherits Form

    Private ReadOnly 读取场景 As Func(Of 声航场景)
    Private ReadOnly 应用增益 As Action(Of UInteger, Single)
    Private ReadOnly 渲染 As 声航渲染接口
    Private ReadOnly 舞台 As New 声航舞台控件()
    Private ReadOnly 选项卡 As New LakeUI.ModernTabControl()
    Friend ReadOnly 渲染页控件 As New 声航渲染页()
    Private ReadOnly 路由标签 As New Label()
    Friend ReadOnly 元素列表 As New LakeUI.ModernListBox()
    Private ReadOnly 增益标签 As New Label()
    Friend ReadOnly 增益条 As New LakeUI.ExcellentTrackBar()
    Private ReadOnly 提示标签 As New Label()
    Private ReadOnly 状态标签 As New Label()
    Private ReadOnly 刷新计时器 As New Timer()
    Private 正在刷新 As Boolean
    Private 正在拖动增益 As Boolean
    Private 当前场景 As 声航场景
    Private 当前元素 As 声航源

    Friend Sub New(读取场景值 As Func(Of 声航场景),
                   应用增益值 As Action(Of UInteger, Single))
        Me.New(读取场景值, 应用增益值, Nothing)
    End Sub

    Friend Sub New(读取场景值 As Func(Of 声航场景),
                   应用增益值 As Action(Of UInteger, Single),
                   渲染值 As 声航渲染接口)
        ArgumentNullException.ThrowIfNull(读取场景值)
        ArgumentNullException.ThrowIfNull(应用增益值)
        读取场景 = 读取场景值
        应用增益 = 应用增益值
        渲染 = 渲染值

        Text = "声航模式"
        BackColor = Color.FromArgb(14, 17, 22)
        ForeColor = Color.White
        StartPosition = FormStartPosition.CenterParent
        AutoScaleDimensions = New SizeF(96.0F, 96.0F)
        AutoScaleMode = AutoScaleMode.Dpi
        MinimumSize = New Size(760, 520)
        Size = New Size(980, 640)
        DoubleBuffered = True
        Font = New Font("Microsoft YaHei UI", 9.0F)

        构建界面()
        AddHandler 渲染页控件.配置提交, AddressOf 提交渲染配置
        AddHandler 渲染页控件.电平重置请求, AddressOf 重置渲染电平
        AddHandler 渲染页控件.Iamf归一化请求, AddressOf 提交Iamf归一化
        刷新计时器.Interval = 300
        AddHandler 刷新计时器.Tick, Sub() 刷新场景()
        AddHandler Shown, Sub()
                              刷新场景()
                              刷新计时器.Start()
                          End Sub
        AddHandler FormClosed, Sub() 刷新计时器.Stop()
    End Sub

    Private Sub 构建界面()
        选项卡.Dock = DockStyle.Fill
        选项卡.Margin = New Padding(0)
        选项卡.TabStripHeight = 36
        选项卡.TabStripBackColor = Color.FromArgb(14, 17, 22)
        选项卡.ContentBackColor = Color.FromArgb(14, 17, 22)
        选项卡.ContentBorderWidth = 0
        选项卡.TabStripPadding = New Padding(12, 4, 12, 0)
        选项卡.TabItemMinWidth = 92
        选项卡.TabItemSpacing = 4
        选项卡.TabItemBorderRadius = 6
        选项卡.TabItemForeColor = Color.FromArgb(150, 160, 172)
        选项卡.TabItemSelectedForeColor = Color.FromArgb(235, 240, 245)
        选项卡.TabItemSelectedBackColor = Color.FromArgb(40, 220, 220, 220)
        选项卡.TabItemHoverBackColor = Color.FromArgb(20, 220, 220, 220)
        选项卡.IndicatorColor = Color.FromArgb(120, 235, 240)
        选项卡.IndicatorHeight = 2
        选项卡.IndicatorPadding = 12
        Controls.Add(选项卡)

        Dim 场景容器 As New Panel With {
            .Dock = DockStyle.Fill,
            .BackColor = Color.FromArgb(14, 17, 22),
            .Margin = New Padding(0)
        }

        舞台.Dock = DockStyle.Fill
        舞台.Margin = New Padding(0)
        场景容器.Controls.Add(舞台)

        Dim 侧栏 As New TableLayoutPanel With {
            .Dock = DockStyle.Right,
            .Width = 300,
            .Padding = New Padding(18, 18, 18, 18),
            .BackColor = Color.FromArgb(20, 24, 30),
            .ColumnCount = 1,
            .RowCount = 7
        }
        侧栏.ColumnStyles.Add(New ColumnStyle(SizeType.Percent, 100.0F))
        侧栏.RowStyles.Add(New RowStyle(SizeType.Absolute, 40.0F))
        侧栏.RowStyles.Add(New RowStyle(SizeType.Absolute, 28.0F))
        侧栏.RowStyles.Add(New RowStyle(SizeType.Absolute, 26.0F))
        侧栏.RowStyles.Add(New RowStyle(SizeType.Absolute, 210.0F))
        侧栏.RowStyles.Add(New RowStyle(SizeType.Absolute, 28.0F))
        侧栏.RowStyles.Add(New RowStyle(SizeType.Absolute, 42.0F))
        侧栏.RowStyles.Add(New RowStyle(SizeType.Percent, 100.0F))
        场景容器.Controls.Add(侧栏)

        渲染页控件.Dock = DockStyle.Fill
        选项卡.Items.Add(New LakeUI.ModernTabControl.ModernTab("场景") With {
            .BoundControl = 场景容器
        })
        选项卡.Items.Add(New LakeUI.ModernTabControl.ModernTab("渲染") With {
            .BoundControl = 渲染页控件
        })
        选项卡.SelectedIndex = 0

        状态标签.Dock = DockStyle.Bottom
        状态标签.Height = 30
        状态标签.TextAlign = ContentAlignment.MiddleLeft
        状态标签.Padding = New Padding(18, 0, 0, 0)
        状态标签.ForeColor = Color.FromArgb(150, 160, 172)
        状态标签.Text = "等待场景…"
        Controls.Add(状态标签)

        Dim 标题 As New Label With {
            .Dock = DockStyle.Fill,
            .Margin = New Padding(0),
            .Text = "声航模式",
            .TextAlign = ContentAlignment.MiddleLeft,
            .Font = New Font("Microsoft YaHei UI", 14.0F, FontStyle.Bold),
            .ForeColor = Color.FromArgb(120, 235, 240)
        }
        侧栏.Controls.Add(标题, 0, 0)

        路由标签.Dock = DockStyle.Fill
        路由标签.Margin = New Padding(0)
        路由标签.TextAlign = ContentAlignment.MiddleLeft
        路由标签.Text = "无空间内容"
        路由标签.ForeColor = Color.FromArgb(170, 180, 192)
        侧栏.Controls.Add(路由标签, 0, 1)

        Dim 列表标题 As New Label With {
            .Dock = DockStyle.Fill,
            .Margin = New Padding(0),
            .Text = "场景源",
            .TextAlign = ContentAlignment.MiddleLeft,
            .ForeColor = Color.FromArgb(200, 210, 220)
        }
        侧栏.Controls.Add(列表标题, 0, 2)

        元素列表.Dock = DockStyle.Fill
        元素列表.Margin = New Padding(0)
        元素列表.BackColor = Color.Transparent
        元素列表.BackColor1 = Color.FromArgb(20, 24, 30)
        元素列表.BorderColor = Color.FromArgb(38, 46, 56)
        元素列表.BorderSize = 0
        元素列表.BorderRadius = 8
        元素列表.ItemHeight = 30
        元素列表.ItemPaddingLeft = 10
        元素列表.ItemHoverColor = Color.FromArgb(20, 220, 220, 220)
        元素列表.ItemSelectedColor = Color.FromArgb(40, 220, 220, 220)
        元素列表.ForeColor = Color.FromArgb(220, 228, 236)
        元素列表.Font = New Font("Microsoft YaHei UI", 9.0F)
        AddHandler 元素列表.SelectedIndexChanged, AddressOf 选择变化
        侧栏.Controls.Add(元素列表, 0, 3)

        增益标签.Dock = DockStyle.Fill
        增益标签.Margin = New Padding(0)
        增益标签.TextAlign = ContentAlignment.MiddleLeft
        增益标签.Text = "元素增益 0.0 dB"
        增益标签.ForeColor = Color.FromArgb(200, 210, 220)
        侧栏.Controls.Add(增益标签, 0, 4)

        增益条.Dock = DockStyle.Fill
        增益条.Margin = New Padding(0)
        增益条.Minimum = -24.0R
        增益条.Maximum = 12.0R
        增益条.SmallChange = 0.1R
        增益条.LargeChange = 0.6R
        增益条.Value = 0.0R
        增益条.Enabled = False
        增益条.TrackColor = Color.FromArgb(120, 255, 255, 255)
        增益条.TrackFillColor = Color.Transparent
        增益条.TrackThickness = 6
        增益条.TrackRadius = 3
        增益条.ThumbColor = Color.OliveDrab
        增益条.ThumbBorderWidth = 0
        增益条.ThumbWidth = 38
        增益条.ThumbHeight = 28
        增益条.ThumbTextMode = LakeUI.ExcellentTrackBar.ThumbTextModeEnum.Value
        增益条.ThumbTextDecimalPlaces = 1
        增益条.ThumbTextColor = Color.White
        AddHandler 增益条.MouseDown, Sub() 正在拖动增益 = True
        AddHandler 增益条.ValueChanged, AddressOf 增益变化
        AddHandler 增益条.MouseUp, AddressOf 提交增益
        侧栏.Controls.Add(增益条, 0, 5)

        提示标签.Dock = DockStyle.Fill
        提示标签.Margin = New Padding(0)
        提示标签.Padding = New Padding(0, 14, 0, 0)
        提示标签.ForeColor = Color.FromArgb(140, 150, 162)
        提示标签.Text = "IAMF 原生内容可调元素增益；授权模块内容由模块自己渲染，这里只读。"
        侧栏.Controls.Add(提示标签, 0, 6)
    End Sub

    ''' <summary>渲染页只读回读：读写都走同一套可选导出，旧内核时整页禁用。</summary>
    Friend Sub 刷新渲染()
        If IsDisposed OrElse Disposing Then Return
        If 渲染 Is Nothing Then
            渲染页控件.同步能力(Nothing)
            Return
        End If
        Dim 能力 As 声航渲染能力 = Nothing
        If 渲染.读取能力 IsNot Nothing Then 能力 = 渲染.读取能力()
        Dim 配置 As 声航渲染配置 = Nothing
        If 渲染.读取配置 IsNot Nothing Then 配置 = 渲染.读取配置()
        If 配置 Is Nothing Then
            渲染页控件.同步能力(能力)
        Else
            渲染页控件.同步(配置, 能力)
        End If
        Dim 电平 As 声航渲染电平 = Nothing
        If 渲染.读取电平 IsNot Nothing Then 电平 = 渲染.读取电平()
        渲染页控件.同步电平(电平)
        Dim Iamf As 声航Iamf信息 = Nothing
        If 渲染.读取Iamf IsNot Nothing Then Iamf = 渲染.读取Iamf()
        渲染页控件.同步Iamf(Iamf)
    End Sub

    Private Sub 提交Iamf归一化(目标Lkfs As Single)
        If 渲染 Is Nothing OrElse 渲染.设置Iamf归一化 Is Nothing Then Return
        If Not 渲染.设置Iamf归一化(目标Lkfs) Then
            状态标签.Text = "IAMF 归一化写入失败：当前会话拒绝或内核不支持。"
        End If
    End Sub

    Private Sub 提交渲染配置(配置 As 声航渲染配置)
        If 渲染 Is Nothing OrElse 渲染.写入配置 Is Nothing Then Return
        If Not 渲染.写入配置(配置) Then
            状态标签.Text = "渲染参数写入失败：当前会话拒绝或内核不支持。"
        End If
    End Sub

    Private Sub 重置渲染电平()
        If 渲染 Is Nothing OrElse 渲染.重置电平 Is Nothing Then Return
        渲染.重置电平()
        刷新渲染()
    End Sub

    Friend Sub 显示(owner As Form)
        If owner IsNot Nothing Then Owner = owner
        If Not Visible Then Show() Else Activate()
        BringToFront()
        刷新场景()
    End Sub

    Friend Sub 刷新场景()
        If IsDisposed OrElse Disposing Then Return
        刷新渲染()
        ' A 300 ms refresh must not yank the thumb out from under the user.
        If 正在拖动增益 Then Return
        Dim 场景 = 读取场景()
        当前场景 = 场景
        渲染页控件.同步场景(场景)
        舞台.场景 = 场景
        舞台.Invalidate()
        正在刷新 = True
        Try
            Dim 保留 = 元素列表.SelectedIndex
            Dim 名称列表 As New List(Of String)
            If 场景 IsNot Nothing Then
                For Each 源 In 场景.源列表
                    名称列表.Add(源.简短名称)
                Next
            End If
            元素列表.Items.Clear()
            元素列表.Items.AddRange(名称列表)
            If 元素列表.Items.Count > 0 Then
                元素列表.SelectedIndex = Math.Clamp(保留, 0, 元素列表.Items.Count - 1)
            End If
        Finally
            正在刷新 = False
        End Try
        If 元素列表.Items.Count > 0 Then
            选择变化(Nothing, EventArgs.Empty)
        Else
            当前元素 = Nothing
        End If

        If 场景 Is Nothing Then
            路由标签.Text = "场景不可用"
            状态标签.Text = "当前内核未提供空间场景，或没有活动会话。"
            增益条.Enabled = False
            更新增益控件()
            Return
        End If

        Select Case 场景.路由
            Case 声航路由.内核原生
                路由标签.Text = "内核原生 · IAMF/多声道"
            Case 声航路由.模块授权
                路由标签.Text = "授权模块 · 只读摘要"
            Case 声航路由.模块直通
                路由标签.Text = "授权模块 · 直通"
            Case Else
                路由标签.Text = "锁定 · 需要授权模块"
        End Select
        状态标签.Text = $"场景源 {场景.源列表.Count} · 头部追踪 {(If(场景.头部追踪, "开", "关"))}"
        更新增益控件()
    End Sub

    Private Sub 选择变化(sender As Object, e As EventArgs)
        If 正在刷新 Then Return
        当前元素 = Nothing
        If 当前场景 Is Nothing Then Return
        Dim 索引 = 元素列表.SelectedIndex
        If 索引 < 0 OrElse 索引 >= 当前场景.源列表.Count Then Return
        当前元素 = 当前场景.源列表(索引)
        增益条.Value = Math.Clamp(CDbl(当前元素.增益Db), 增益条.Minimum, 增益条.Maximum)
        更新增益控件()
    End Sub

    Private Sub 更新增益控件()
        Dim 可编辑 = 当前场景 IsNot Nothing AndAlso 当前场景.可编辑IAMF增益 AndAlso 当前元素 IsNot Nothing
        增益条.Enabled = 可编辑
        增益标签.Text = If(当前元素 Is Nothing,
            "元素增益 —",
            $"元素增益 {增益条.Value:0.0} dB")
        提示标签.Text = If(可编辑,
            "拖动后松开写入内核；范围由 IAMF 元素声明限制，越界会被拒绝。",
            If(当前场景 IsNot Nothing AndAlso 当前场景.路由 = 声航路由.模块授权,
               "模块自己渲染和定位；宿主不二次空间化，也不伪造对象坐标。",
               "当前内容没有可调 IAMF 元素；舞台只显示内核/模块报告的事实。"))
    End Sub

    Private Sub 增益变化(sender As Object, e As EventArgs)
        增益标签.Text = $"元素增益 {增益条.Value:0.0} dB"
    End Sub

    Friend Sub 提交增益(sender As Object, e As EventArgs)
        正在拖动增益 = False
        If 当前元素 Is Nothing OrElse 当前场景 Is Nothing OrElse Not 当前场景.可编辑IAMF增益 Then Return
        应用增益(当前元素.标识, CSng(增益条.Value))
    End Sub

    Private 已释放计时器 As Boolean
    Private 已应用DPI缩放 As Boolean
    Protected Overrides Sub OnLoad(e As EventArgs)
        MyBase.OnLoad(e)
        ' 代码建窗不会带设计器里的 96 DPI 基准；补一次，避免 150% 下固定布局被压扁。
        If Not 已应用DPI缩放 Then
            已应用DPI缩放 = True
            AutoScaleDimensions = New SizeF(96.0F, 96.0F)
            PerformAutoScale()
        End If
    End Sub

    Protected Overrides Sub Dispose(disposing As Boolean)
        If disposing AndAlso Not 已释放计时器 Then
            已释放计时器 = True
            刷新计时器.Stop()
            刷新计时器.Dispose()
            ' LakeUI 标签页在窗体隐藏时会重新显示绑定控件，先解绑避免碰到已释放的页。
            If Not 选项卡.IsDisposed Then
                For Each 项 In 选项卡.Items
                    项.BoundControl = Nothing
                Next
            End If
        End If
        MyBase.Dispose(disposing)
    End Sub
End Class

''' <summary>极坐标舞台：只画报告过的方位；没有坐标的源放在外圈并标记“未定位”。</summary>
Friend NotInheritable Class 声航舞台控件
    Inherits Control

    Private ReadOnly 轴字体 As New Font("Microsoft YaHei UI", 8.0F)
    Private ReadOnly 源字体 As New Font("Microsoft YaHei UI", 8.0F)
    Private ReadOnly 未定位字体 As New Font("Microsoft YaHei UI", 7.0F)
    Private ReadOnly 空场景字体 As New Font("Microsoft YaHei UI", 13.0F)

    <DesignerSerializationVisibility(DesignerSerializationVisibility.Hidden)>
    Friend Property 场景 As 声航场景

    Friend Sub New()
        DoubleBuffered = True
        BackColor = Color.FromArgb(12, 15, 20)
        SetStyle(ControlStyles.ResizeRedraw Or ControlStyles.OptimizedDoubleBuffer Or
                 ControlStyles.AllPaintingInWmPaint Or ControlStyles.UserPaint, True)
    End Sub

    Protected Overrides Sub OnPaint(e As PaintEventArgs)
        MyBase.OnPaint(e)
        Dim g = e.Graphics
        g.SmoothingMode = SmoothingMode.AntiAlias
        g.TextRenderingHint = Drawing.Text.TextRenderingHint.ClearTypeGridFit
        g.Clear(BackColor)

        Dim 中心 As New PointF(ClientSize.Width * 0.48F, ClientSize.Height * 0.5F)
        Dim 半径 = Math.Max(80.0F, Math.Min(ClientSize.Width * 0.42F, ClientSize.Height * 0.42F))
        Using 网格笔 As New Pen(Color.FromArgb(48, 90, 160), 1.0F)
            For Each 比例 In {0.33F, 0.66F, 1.0F}
                g.DrawEllipse(网格笔, 中心.X - 半径 * 比例, 中心.Y - 半径 * 比例,
                    半径 * 比例 * 2, 半径 * 比例 * 2)
            Next
            g.DrawLine(网格笔, 中心.X - 半径, 中心.Y, 中心.X + 半径, 中心.Y)
            g.DrawLine(网格笔, 中心.X, 中心.Y - 半径, 中心.X, 中心.Y + 半径)
        End Using

        Using 轴笔 As New Pen(Color.FromArgb(70, 130, 210), 1.0F)
            g.DrawLine(轴笔, 中心.X, 中心.Y, 中心.X, 中心.Y - 半径)
            g.DrawString("前", 轴字体, Brushes.SlateGray,
                中心.X + 6, 中心.Y - 半径 - 2)
            g.DrawString("L", 轴字体, Brushes.SlateGray,
                中心.X - 半径 - 14, 中心.Y - 6)
            g.DrawString("R", 轴字体, Brushes.SlateGray,
                中心.X + 半径 + 4, 中心.Y - 6)
        End Using

        ' 听者
        Using 听者刷 As New SolidBrush(Color.FromArgb(120, 235, 240))
            g.FillEllipse(听者刷, 中心.X - 5, 中心.Y - 5, 10, 10)
        End Using

        If 场景 Is Nothing OrElse 场景.源列表.Count = 0 Then
            Dim 文案 = If(场景 IsNot Nothing AndAlso 场景.路由 = 声航路由.锁定,
                "需要授权模块", "无可用空间源")
            Dim 大小 = g.MeasureString(文案, 空场景字体)
            g.DrawString(文案, 空场景字体, Brushes.SlateGray,
                中心.X - 大小.Width / 2, 中心.Y + 42)
            Return
        End If

        Dim 无坐标计数 As Integer = 0
        For Each 源 In 场景.源列表
            Dim 有坐标 = 源.极坐标 OrElse Math.Abs(源.位置X) + Math.Abs(源.位置Y) + Math.Abs(源.位置Z) > 0.0001F
            Dim x, y As Single
            If 有坐标 Then
                Dim 方位, 仰角 As Single
                If 源.极坐标 Then
                    方位 = 源.方位角 : 仰角 = 源.仰角
                Else
                    方位 = CSng(Math.Atan2(源.位置X, 源.位置Z) * 180.0 / Math.PI)
                    仰角 = CSng(Math.Asin(Math.Clamp(源.位置Y, -1.0F, 1.0F)) * 180.0 / Math.PI)
                End If
                Dim 距离 = Math.Min(1.0F, Math.Abs(仰角) / 90.0F)
                Dim 水平 = CSng(Math.Cos(仰角 * Math.PI / 180.0)) * (1.0F - 0.15F * 距离)
                x = 中心.X + CSng(Math.Sin(方位 * Math.PI / 180.0)) * 半径 * 水平
                y = 中心.Y - CSng(Math.Sin(仰角 * Math.PI / 180.0)) * 半径
            Else
                无坐标计数 += 1
                Dim 角度 = -90.0 + 无坐标计数 * 28.0
                x = 中心.X + CSng(Math.Cos(角度 * Math.PI / 180.0)) * 半径 * 0.92F
                y = 中心.Y + CSng(Math.Sin(角度 * Math.PI / 180.0)) * 半径 * 0.92F
            End If

            Dim 颜色 = 源类型颜色(源.类型)
            Using 线笔 As New Pen(Color.FromArgb(90, 颜色), 1.0F)
                g.DrawLine(线笔, 中心, New PointF(x, y))
            End Using
            Using 刷 As New SolidBrush(颜色)
                g.FillEllipse(刷, x - 5, y - 5, 10, 10)
            End Using
            g.DrawString(源.简短名称, 源字体, Brushes.Gainsboro,
                x + 8, y - 7)
            If Not 有坐标 Then
                g.DrawString("未定位", 未定位字体, Brushes.SlateGray,
                    x + 8, y + 6)
            End If
        Next
    End Sub

    Private Shared Function 源类型颜色(类型 As 声航源类型) As Color
        Select Case 类型
            Case 声航源类型.对象 : Return Color.FromArgb(255, 120, 120)
            Case 声航源类型.声床 : Return Color.FromArgb(120, 210, 170)
            Case 声航源类型.HOA : Return Color.FromArgb(255, 200, 100)
            Case Else : Return Color.FromArgb(150, 160, 220)
        End Select
    End Function

    Private 已释放字体 As Boolean
    Protected Overrides Sub Dispose(disposing As Boolean)
        If disposing AndAlso Not 已释放字体 Then
            已释放字体 = True
            轴字体.Dispose()
            源字体.Dispose()
            未定位字体.Dispose()
            空场景字体.Dispose()
        End If
        MyBase.Dispose(disposing)
    End Sub
End Class
