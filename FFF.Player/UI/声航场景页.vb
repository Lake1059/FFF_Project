Option Strict On
Imports System.Drawing.Drawing2D
Imports System.Drawing.Text
Imports System.Numerics

''' <summary>声航场景页：空间舞台、真实 PCM 电平、输出链路与 IAMF 对象编辑宿主。</summary>
Friend NotInheritable Class 声航场景页
    Inherits UserControl

    Friend ReadOnly 舞台 As New 声航空间舞台()
    Friend ReadOnly 电平卡 As New 声航电平卡()
    Friend ReadOnly 链路栏 As New 声航链路栏()
    Friend ReadOnly 元素宿主 As New Panel()

    Private Shared ReadOnly 页背景 As Color = Color.FromArgb(10, 13, 18)

    Friend Sub New()
        AutoScaleMode = AutoScaleMode.None
        BackColor = 页背景
        Padding = New Padding(0)
        DoubleBuffered = True

        舞台.Dock = DockStyle.None
        舞台.Margin = New Padding(0)
        Controls.Add(舞台)

        链路栏.Dock = DockStyle.None
        链路栏.Margin = New Padding(0)
        Controls.Add(链路栏)

        元素宿主.Dock = DockStyle.None
        元素宿主.Margin = New Padding(0)
        元素宿主.Padding = New Padding(0, 0, 0, 10)
        元素宿主.BackColor = Color.Transparent
        元素宿主.Visible = False
        Controls.Add(元素宿主)

        电平卡.Dock = DockStyle.None
        电平卡.Margin = New Padding(0)
        Controls.Add(电平卡)
    End Sub

    Protected Overrides Sub OnLayout(e As LayoutEventArgs)
        MyBase.OnLayout(e)
        排布()
    End Sub

    Private Sub 排布()
        Dim w = ClientSize.Width
        Dim h = ClientSize.Height
        If w < 40 OrElse h < 40 Then Return
        Dim 边距 = 14
        Dim 栏宽 = Math.Max(250, Math.Min(372, CInt(w * 0.27)))
        Dim 底高 = Math.Max(150, Math.Min(206, CInt(h * 0.265)))
        Dim 间距 = 10
        Dim 舞台宽 = Math.Max(200, w - 边距 * 2 - 栏宽 - 间距)
        Dim 舞台高 = Math.Max(150, h - 边距 * 2 - 底高 - 间距)
        舞台.Bounds = New Rectangle(边距, 边距, 舞台宽, 舞台高)
        Dim 右X = 边距 + 舞台宽 + 间距
        If 元素宿主.Visible Then
            Dim 抽屉高 = Math.Max(190, Math.Min(255, CInt(舞台高 * 0.51)))
            Dim 链高 = Math.Max(150, 舞台高 - 抽屉高 - 间距)
            链路栏.Bounds = New Rectangle(右X, 边距, 栏宽, 链高)
            元素宿主.Bounds = New Rectangle(右X, 边距 + 链高 + 间距, 栏宽, 抽屉高)
        Else
            链路栏.Bounds = New Rectangle(右X, 边距, 栏宽, 舞台高)
            元素宿主.Bounds = Rectangle.Empty
        End If
        电平卡.Bounds = New Rectangle(边距, 边距 + 舞台高 + 间距, w - 边距 * 2, 底高)
    End Sub

    Friend Sub 同步(场景 As 声航场景, 快照 As 声航监听快照, 有快照 As Boolean,
                    元素电平 As IReadOnlyList(Of 声航元素电平), 当前元素 As 声航源)
        舞台.同步(场景, 快照, 有快照, 元素电平, 当前元素)
        电平卡.同步(场景, 快照, 有快照)
        链路栏.同步(场景, 快照, 有快照)

        Dim 可编辑 = 场景 IsNot Nothing AndAlso 场景.可编辑IAMF增益
        If 元素宿主.Visible <> 可编辑 Then
            元素宿主.Visible = 可编辑
            排布()
        End If
    End Sub

    ''' <summary>底栏 100 ms 刷新时只推测量，不重建列表或场景。</summary>
    Friend Sub 更新测量(快照 As 声航监听快照, 有快照 As Boolean)
        舞台.更新测量(快照, 有快照)
        电平卡.更新测量(快照, 有快照)
        链路栏.更新测量(快照, 有快照)
    End Sub
End Class

''' <summary>按 Windows 扬声器位与 WAVE 槽位顺序摆放节目声床；没有掩码时退回数量顺序。</summary>
Friend NotInheritable Class 声航布局槽位
    Public 索引 As Integer
    Public 名称 As String = "CH"
    Public 角度 As Single
    Public 半径比例 As Single = 0.92F
    Public 高度层 As Boolean
    Public 低音 As Boolean
    Public 位 As UInteger
End Class

Friend Module 声航扬声器布局
    Friend Function 节目声道数(场景 As 声航场景, 快照 As 声航监听快照) As Integer
        Dim 声床 As 声航源 = Nothing
        If 场景 IsNot Nothing Then
            For Each 源 In 场景.源列表
                If 源.类型 = 声航源类型.声床 Then
                    声床 = 源
                    Exit For
                End If
            Next
        End If
        Dim 数 = If(声床 IsNot Nothing, CInt(声床.声道数), 0)
        If 快照.programmeChannels > CUInt(数) Then 数 = CInt(快照.programmeChannels)
        If 数 <= 0 Then 数 = CInt(快照.channels)
        Return Math.Clamp(数, 0, 24)
    End Function

    Friend Function 生成(掩码 As UInteger, 数量 As Integer, 场景 As 声航场景,
                         快照 As 声航监听快照) As List(Of 声航布局槽位)
        Dim 结果 As New List(Of 声航布局槽位)()
        Dim 节目数 = 节目声道数(场景, 快照)
        If 数量 <= 0 Then 数量 = 节目数
        If 数量 <= 0 Then Return 结果

        Dim 使用掩码 = 掩码 <> 0UI AndAlso BitOperations.PopCount(掩码) = 数量
        If 使用掩码 Then
            Dim 剩余 = 掩码
            Dim 索引 = 0
            While 剩余 <> 0UI AndAlso 索引 < 数量
                Dim 位 = 剩余 And (剩余 Xor (剩余 - 1UI))
                结果.Add(位槽(位, 索引))
                剩余 = 剩余 And (剩余 - 1UI)
                索引 += 1
            End While
            If 结果.Count = 数量 Then Return 结果
            结果.Clear()
        End If

        For i = 0 To 数量 - 1
            结果.Add(顺序槽(i, 数量))
        Next
        Return 结果
    End Function

    Private Function 位槽(位 As UInteger, 索引 As Integer) As 声航布局槽位
        Dim 项 As New 声航布局槽位 With {.索引 = 索引, .位 = 位}
        Select Case 位
            Case 1UI : 项.名称 = "FL" : 项.角度 = -30.0F
            Case 2UI : 项.名称 = "FR" : 项.角度 = 30.0F
            Case 4UI : 项.名称 = "FC" : 项.角度 = 0.0F : 项.半径比例 = 0.80F
            Case 8UI : 项.名称 = "LFE" : 项.角度 = 180.0F : 项.半径比例 = 1.02F : 项.低音 = True
            Case &H10UI : 项.名称 = "BL" : 项.角度 = -115.0F
            Case &H20UI : 项.名称 = "BR" : 项.角度 = 115.0F
            Case &H40UI : 项.名称 = "FLC" : 项.角度 = -45.0F : 项.半径比例 = 0.84F
            Case &H80UI : 项.名称 = "FRC" : 项.角度 = 45.0F : 项.半径比例 = 0.84F
            Case &H100UI : 项.名称 = "BC" : 项.角度 = 180.0F
            Case &H200UI : 项.名称 = "SL" : 项.角度 = -90.0F : 项.半径比例 = 0.96F
            Case &H400UI : 项.名称 = "SR" : 项.角度 = 90.0F : 项.半径比例 = 0.96F
            Case &H800UI : 项.名称 = "TC" : 项.角度 = 0.0F : 项.半径比例 = 0.50F : 项.高度层 = True
            Case &H1000UI : 项.名称 = "TFL" : 项.角度 = -45.0F : 项.半径比例 = 0.54F : 项.高度层 = True
            Case &H2000UI : 项.名称 = "TFC" : 项.角度 = 0.0F : 项.半径比例 = 0.44F : 项.高度层 = True
            Case &H4000UI : 项.名称 = "TFR" : 项.角度 = 45.0F : 项.半径比例 = 0.54F : 项.高度层 = True
            Case &H8000UI : 项.名称 = "TBL" : 项.角度 = -135.0F : 项.半径比例 = 0.54F : 项.高度层 = True
            Case &H10000UI : 项.名称 = "TBC" : 项.角度 = 180.0F : 项.半径比例 = 0.48F : 项.高度层 = True
            Case &H20000UI : 项.名称 = "TBR" : 项.角度 = 135.0F : 项.半径比例 = 0.54F : 项.高度层 = True
            Case Else
                项.名称 = $"CH{索引 + 1}"
                项.角度 = CSng(索引 * 360.0 / Math.Max(1, 索引 + 1))
        End Select
        Return 项
    End Function

    Private Function 顺序槽(索引 As Integer, 数量 As Integer) As 声航布局槽位
        Dim 名称表 As String() = {"FL", "FR", "FC", "LFE", "BL", "BR", "SL", "SR",
                                  "TFL", "TFR", "TBL", "TBR", "TC", "TBC", "FLC", "FRC"}
        Dim 角度表 As Single() = {-30.0F, 30.0F, 0.0F, 180.0F, -115.0F, 115.0F, -90.0F, 90.0F,
                                  -45.0F, 45.0F, -135.0F, 135.0F, 0.0F, 180.0F, -45.0F, 45.0F}
        Dim 项 As New 声航布局槽位 With {.索引 = 索引}
        If 数量 = 1 Then
            项.名称 = "FC" : 项.角度 = 0.0F : 项.半径比例 = 0.72F
            Return 项
        End If
        If 数量 = 2 Then
            项.名称 = If(索引 = 0, "FL", "FR")
            项.角度 = If(索引 = 0, -30.0F, 30.0F)
            Return 项
        End If
        If 索引 < 名称表.Length AndAlso (数量 <= 8 OrElse 索引 < 12) Then
            项.名称 = 名称表(索引)
            项.角度 = 角度表(索引)
            项.高度层 = 索引 >= 8 AndAlso 索引 < 12
            If 项.高度层 Then 项.半径比例 = 0.54F
            If 项.名称 = "LFE" Then 项.低音 = True : 项.半径比例 = 1.02F
            If 项.名称 = "FC" Then 项.半径比例 = 0.80F
            Return 项
        End If
        项.名称 = $"CH{索引 + 1}"
        项.角度 = CSng(-90.0 + 360.0 * 索引 / 数量)
        项.半径比例 = 0.86F
        If 数量 > 12 AndAlso 索引 >= 12 Then 项.高度层 = True : 项.半径比例 = 0.52F
        Return 项
    End Function
End Module

Friend Module 声航绘制
    Friend ReadOnly 青 As Color = Color.FromArgb(53, 224, 200)
    Friend ReadOnly 蓝 As Color = Color.FromArgb(89, 168, 255)
    Friend ReadOnly 琥 As Color = Color.FromArgb(244, 184, 96)
    Friend ReadOnly 红 As Color = Color.FromArgb(255, 107, 107)
    Friend ReadOnly 卡背景 As Color = Color.FromArgb(17, 23, 31)
    Friend ReadOnly 卡背景二 As Color = Color.FromArgb(21, 28, 38)
    Friend ReadOnly 边线 As Color = Color.FromArgb(34, 47, 61)
    Friend ReadOnly 文字 As Color = Color.FromArgb(220, 228, 238)
    Friend ReadOnly 次要 As Color = Color.FromArgb(138, 151, 168)

    Friend Function 圆角路径(矩形 As RectangleF, 半径 As Single) As GraphicsPath
        Dim 路径 As New GraphicsPath()
        Dim r = Math.Max(0.0F, Math.Min(半径, Math.Min(矩形.Width, 矩形.Height) / 2.0F))
        If r <= 0.0F Then
            路径.AddRectangle(矩形)
            Return 路径
        End If
        路径.AddArc(矩形.X, 矩形.Y, r * 2, r * 2, 180, 90)
        路径.AddArc(矩形.Right - r * 2, 矩形.Y, r * 2, r * 2, 270, 90)
        路径.AddArc(矩形.Right - r * 2, 矩形.Bottom - r * 2, r * 2, r * 2, 0, 90)
        路径.AddArc(矩形.X, 矩形.Bottom - r * 2, r * 2, r * 2, 90, 90)
        路径.CloseFigure()
        Return 路径
    End Function

    Friend Sub 填充圆角(g As Graphics, 矩形 As RectangleF, 半径 As Single, 颜色 As Color)
        Using 路径 = 圆角路径(矩形, 半径), 刷 As New SolidBrush(颜色)
            g.FillPath(刷, 路径)
        End Using
    End Sub

    Friend Sub 描边圆角(g As Graphics, 矩形 As RectangleF, 半径 As Single, 颜色 As Color, 宽 As Single)
        Using 路径 = 圆角路径(矩形, 半径), 笔 As New Pen(颜色, 宽)
            g.DrawPath(笔, 路径)
        End Using
    End Sub

    Friend Function 线性分贝(值 As Single) As Single
        If Single.IsFinite(值) AndAlso 值 > 0.0F Then Return 20.0F * MathF.Log10(值)
        Return -120.0F
    End Function

    Friend Function 分贝文本(值 As Single) As String
        If Not Single.IsFinite(值) OrElse 值 <= -120.0F Then Return "—"
        Return 值.ToString("0.0")
    End Function

    Friend Function 路由文本(路由 As 声航路由) As String
        Select Case 路由
            Case 声航路由.内核原生 : Return "内核原生"
            Case 声航路由.模块授权 : Return "授权模块"
            Case 声航路由.模块直通 : Return "模块直通"
            Case Else : Return "需要授权"
        End Select
    End Function

    Friend Function 路由颜色(路由 As 声航路由) As Color
        Select Case 路由
            Case 声航路由.内核原生 : Return 青
            Case 声航路由.模块授权 : Return 蓝
            Case 声航路由.模块直通 : Return 琥
            Case Else : Return 红
        End Select
    End Function

    Friend Function 电平颜色(db As Single) As Color
        If db >= -0.5F Then Return 红
        If db >= -6.0F Then Return 琥
        Return 青
    End Function
End Module

''' <summary>空间舞台：节目声床按声道掩码摆位，物理输出电平只在槽位数一致时逐路显示。</summary>
Friend NotInheritable Class 声航空间舞台
    Inherits Control

    Private ReadOnly 标题字体 As New Font("Microsoft YaHei UI", 13.5F, FontStyle.Bold)
    Private ReadOnly 正文 As New Font("Microsoft YaHei UI", 9.0F)
    Private ReadOnly 小字 As New Font("Microsoft YaHei UI", 8.0F)
    Private ReadOnly 微字 As New Font("Microsoft YaHei UI", 7.5F)
    Private ReadOnly 空字体 As New Font("Microsoft YaHei UI", 11.0F)

    Private _场景 As 声航场景
    Private _快照 As New 声航监听快照()
    Private _有快照 As Boolean
    Private _电平列表 As IReadOnlyList(Of 声航元素电平)
    Private _当前元素 As 声航源

    Friend Sub New()
        DoubleBuffered = True
        BackColor = Color.FromArgb(10, 13, 18)
        SetStyle(ControlStyles.ResizeRedraw Or ControlStyles.OptimizedDoubleBuffer Or
                 ControlStyles.AllPaintingInWmPaint Or ControlStyles.UserPaint, True)
    End Sub

    Friend Sub 同步(场景 As 声航场景, 快照 As 声航监听快照, 有快照 As Boolean,
                    电平列表 As IReadOnlyList(Of 声航元素电平), 当前元素 As 声航源)
        _场景 = 场景
        _快照 = 快照
        _有快照 = 有快照
        _电平列表 = 电平列表
        _当前元素 = 当前元素
        Invalidate()
    End Sub

    Friend Sub 更新测量(快照 As 声航监听快照, 有快照 As Boolean)
        _快照 = 快照
        _有快照 = 有快照
        Invalidate()
    End Sub

    Protected Overrides Sub OnPaint(e As PaintEventArgs)
        MyBase.OnPaint(e)
        Dim g = e.Graphics
        g.SmoothingMode = SmoothingMode.AntiAlias
        g.TextRenderingHint = TextRenderingHint.ClearTypeGridFit
        g.Clear(BackColor)
        If ClientSize.Width < 10 OrElse ClientSize.Height < 10 Then Return

        Dim 卡 = New RectangleF(0, 0, ClientSize.Width - 1, ClientSize.Height - 1)
        填充圆角(g, 卡, 12, 卡背景)
        描边圆角(g, 卡, 12, 边线, 1)

        Dim 节目数 = 声航扬声器布局.节目声道数(_场景, _快照)
        Dim 槽 = 声航扬声器布局.生成(_快照.channelMask, 节目数, _场景, _快照)
        Dim 有逐路 = _有快照 AndAlso _快照.channels > 0UI AndAlso CInt(_快照.channels) = 节目数

        ' 标题与状态胶囊
        g.DrawString("空间舞台", 标题字体, New SolidBrush(文字), 20, 16)
        g.DrawString("按节目声床布局摆放；电平只读取物理 PCM 槽位", 小字, New SolidBrush(次要), 21, 44)

        Dim 胶囊Y = 17.0F
        Dim 路由 = If(_场景 Is Nothing, 声航路由.锁定, _场景.路由)
        Dim 路由宽 = 绘制胶囊(g, ClientSize.Width - 20, 胶囊Y, 路由文本(路由), 路由颜色(路由), True)
        胶囊Y += 28
        Dim 追踪 = If(_场景 IsNot Nothing AndAlso _场景.头部追踪, "头部追踪 开", "头部追踪 关")
        绘制胶囊(g, ClientSize.Width - 20, 胶囊Y, 追踪, 次要, False)
        If 节目数 > 0 Then
            Dim 输出数 = If(_有快照, CInt(_快照.channels), 0)
            Dim 文本 = If(有逐路, $"节目 {节目数}ch · 输出 {输出数}ch", $"节目 {节目数}ch · 输出 {输出数}ch 下混")
            绘制胶囊(g, ClientSize.Width - 20, 胶囊Y + 28, 文本, If(有逐路, 青, 琥), False)
        End If

        Dim 顶 = 78.0F
        Dim 底 = ClientSize.Height - 30.0F
        If 底 - 顶 < 120 Then 底 = 顶 + 120
        Dim 中心 = New PointF(ClientSize.Width * 0.5F, 顶 + (底 - 顶) * 0.53F)
        Dim 半径X = Math.Max(110.0F, Math.Min(ClientSize.Width * 0.42F, (底 - 顶) * 0.72F))
        Dim 半径Y = Math.Max(80.0F, (底 - 顶) * 0.43F)

        ' 网格：同心椭圆 + 左右/前后轴线
        Using 网格 As New Pen(Color.FromArgb(44, 73, 105), 1.0F)
            g.DrawEllipse(网格, 中心.X - 半径X, 中心.Y - 半径Y, 半径X * 2, 半径Y * 2)
            g.DrawEllipse(网格, 中心.X - 半径X * 0.52F, 中心.Y - 半径Y * 0.52F, 半径X * 1.04F, 半径Y * 1.04F)
        End Using
        Using 轴 As New Pen(Color.FromArgb(32, 66, 96), 1.0F)
            g.DrawLine(轴, 中心.X - 半径X, 中心.Y, 中心.X + 半径X, 中心.Y)
            g.DrawLine(轴, 中心.X, 中心.Y - 半径Y, 中心.X, 中心.Y + 半径Y)
        End Using
        g.DrawString("前墙", 微字, New SolidBrush(Color.FromArgb(100, 120, 140)), 中心.X - 12, 中心.Y - 半径Y - 18)
        g.DrawString("后墙", 微字, New SolidBrush(Color.FromArgb(100, 120, 140)), 中心.X - 12, 中心.Y + 半径Y + 6)

        ' 听者
        Using 刷 As New SolidBrush(Color.FromArgb(53, 224, 200))
            g.FillEllipse(刷, 中心.X - 4, 中心.Y - 5, 8, 8)
        End Using
        Using 笔 As New Pen(Color.FromArgb(100, 53, 224, 200), 1.0F)
            g.DrawEllipse(笔, 中心.X - 13, 中心.Y - 13, 26, 26)
        End Using

        If 槽.Count = 0 Then
            Dim 文案 = If(_场景 IsNot Nothing AndAlso _场景.路由 = 声航路由.锁定,
                "需要授权模块", "等待多声道 PCM 或 IAMF 场景")
            Dim 大小 = g.MeasureString(文案, 空字体)
            g.DrawString(文案, 空字体, New SolidBrush(次要), 中心.X - 大小.Width / 2, 中心.Y + 52)
            If _场景 IsNot Nothing AndAlso _场景.路由 = 声航路由.锁定 Then
                g.DrawString("授权模块自己渲染和定位；宿主不伪造对象坐标。", 小字,
                    New SolidBrush(次要), 中心.X - 170, 中心.Y + 80)
            End If
            Return
        End If

        ' 音箱
        For Each 项 In 槽
            Dim x, y As Single
            If 项.低音 Then
                x = 中心.X
                y = 中心.Y + 半径Y * 1.02F
            Else
                Dim 弧度 = 项.角度 * Math.PI / 180.0
                x = 中心.X + CSng(Math.Sin(弧度)) * 半径X * 项.半径比例
                y = 中心.Y - CSng(Math.Cos(弧度)) * 半径Y * 项.半径比例
            End If
            Dim db = -120.0F
            If 有逐路 AndAlso 项.索引 < _快照.peak.Length AndAlso 项.索引 < CInt(_快照.channels) Then
                db = 线性分贝(_快照.peak(项.索引))
            End If
            绘制音箱(g, 项, x, y, db, 有逐路)
        Next

        ' 非声床对象
        Dim 已绘对象 = 0
        If _场景 IsNot Nothing Then
            For Each 源 In _场景.源列表
                If 源.类型 = 声航源类型.声床 Then Continue For
                If 已绘对象 >= 8 Then
                    g.DrawString($"+{_场景.源列表.Count - 已绘对象 - 1} 个对象", 小字,
                        New SolidBrush(次要), 20, ClientSize.Height - 28)
                    Exit For
                End If
                Dim 有坐标 = 源.极坐标 OrElse Math.Abs(源.位置X) + Math.Abs(源.位置Y) + Math.Abs(源.位置Z) > 0.0001F
                If Not 有坐标 Then Continue For
                Dim 方位 = If(源.极坐标, 源.方位角, CSng(Math.Atan2(源.位置X, 源.位置Z) * 180.0 / Math.PI))
                Dim 仰角 = If(源.极坐标, 源.仰角, CSng(Math.Asin(Math.Clamp(源.位置Y, -1.0F, 1.0F)) * 180.0 / Math.PI))
                Dim 距 = 0.76F * CSng(Math.Cos(Math.Clamp(仰角, -89.0F, 89.0F) * Math.PI / 180.0))
                Dim 弧度 = 方位 * Math.PI / 180.0
                Dim x = 中心.X + CSng(Math.Sin(弧度)) * 半径X * 距
                Dim y = 中心.Y - CSng(Math.Cos(弧度)) * 半径Y * 距 - CSng(Math.Sin(仰角 * Math.PI / 180.0)) * 半径Y * 0.34F
                绘制对象(g, 源, x, y, 源 Is _当前元素)
                已绘对象 += 1
            Next
        End If

        ' 底部图例
        g.DrawString(If(有逐路, "● 实时物理峰值", "○ 节目布局 · 逐路电平不可用"), 微字,
            New SolidBrush(If(有逐路, 青, 次要)), 20, ClientSize.Height - 24)
        Dim 源数 = If(_场景 Is Nothing, 0, _场景.源列表.Count)
        Dim 右字 = $"场景源 {源数}"
        Dim 右宽 = g.MeasureString(右字, 微字).Width
        g.DrawString(右字, 微字, New SolidBrush(次要), ClientSize.Width - 20 - 右宽, ClientSize.Height - 24)
    End Sub

    Private Sub 绘制音箱(g As Graphics, 项 As 声航布局槽位, x As Single, y As Single, db As Single, 有逐路 As Boolean)
        Dim 宽 = If(项.高度层, 68.0F, 78.0F)
        Dim 高 = If(项.高度层, 34.0F, 38.0F)
        Dim 矩形 = New RectangleF(x - 宽 / 2, y - 高 / 2, 宽, 高)
        Dim 色 = If(有逐路, 电平颜色(db), 次要)
        填充圆角(g, 矩形, 7, 卡背景二)
        描边圆角(g, 矩形, 7, Color.FromArgb(If(有逐路, 170, 80), 色), 1)
        If 有逐路 AndAlso db > -45.0F Then
            填充圆角(g, 矩形, 7, Color.FromArgb(18, 色))
        End If
        Using sf As New StringFormat With {.Alignment = StringAlignment.Center, .LineAlignment = StringAlignment.Center}
            g.DrawString(项.名称, 小字, New SolidBrush(If(项.高度层, 蓝, 文字)),
                New RectangleF(矩形.X, 矩形.Y + 6, 矩形.Width, 16), sf)
        End Using
        Dim 值文本 = If(有逐路, $"{分贝文本(db)} dB", "节目布局")
        Using sf As New StringFormat With {.Alignment = StringAlignment.Center, .LineAlignment = StringAlignment.Center}
            g.DrawString(值文本, 小字, New SolidBrush(If(有逐路, 色, 次要)),
                New RectangleF(矩形.X, 矩形.Y + 22, 矩形.Width, 12), sf)
        End Using
        ' 电平条
        Dim 条 = New RectangleF(矩形.X + 9, 矩形.Bottom - 4, 矩形.Width - 18, 3)
        Using 刷 As New SolidBrush(Color.FromArgb(38, 50, 64))
            g.FillRectangle(刷, 条)
        End Using
        If 有逐路 Then
            Dim 比例 = Math.Clamp((db + 60.0F) / 60.0F, 0.0F, 1.0F)
            Using 刷 As New SolidBrush(色)
                g.FillRectangle(刷, 条.X, 条.Y, 条.Width * 比例, 条.Height)
            End Using
        End If
    End Sub

    Private Sub 绘制对象(g As Graphics, 源 As 声航源, x As Single, y As Single, 选中 As Boolean)
        Dim 色 = If(源.类型 = 声航源类型.HOA, 琥, 红)
        Using 笔 As New Pen(Color.FromArgb(55, 色), 1.0F)
            g.DrawLine(笔, ClientSize.Width * 0.5F, ClientSize.Height * 0.55F, x, y)
        End Using
        If 选中 Then
            Using 刷 As New SolidBrush(Color.FromArgb(60, 色))
                g.FillEllipse(刷, x - 13, y - 13, 26, 26)
            End Using
        End If
        Using 刷 As New SolidBrush(色)
            g.FillEllipse(刷, x - 5, y - 5, 10, 10)
        End Using
        Dim db = -120.0F
        If _电平列表 IsNot Nothing Then
            For Each 项 In _电平列表
                If 项.标识 = 源.标识 Then
                    db = 线性分贝(项.峰值)
                    Exit For
                End If
            Next
        End If
        Dim 文本 = $"{源.简短名称}  {If(db > -120.0F, $"{分贝文本(db)} dB", "—")}"
        Dim 文本宽 = g.MeasureString(文本, 微字).Width
        Dim 文本X = If(x > ClientSize.Width * 0.5F, x - 9 - 文本宽, x + 9)
        g.DrawString(文本, 微字, New SolidBrush(If(选中, 文字, 次要)), 文本X, y - 8)
    End Sub

    Private Function 绘制胶囊(g As Graphics, 右边缘 As Single, y As Single, 文本 As String, 色 As Color, 强调 As Boolean) As Single
        Dim 大小 = g.MeasureString(文本, 小字)
        Dim 宽 = 大小.Width + 18
        Dim 矩形 = New RectangleF(右边缘 - 宽, y, 宽, 23)
        填充圆角(g, 矩形, 5, Color.FromArgb(24, 色))
        描边圆角(g, 矩形, 5, Color.FromArgb(110, 色), 1)
        Using sf As New StringFormat With {.Alignment = StringAlignment.Center, .LineAlignment = StringAlignment.Center}
            g.DrawString(文本, 小字, New SolidBrush(If(强调, 色, 文字)), 矩形, sf)
        End Using
        Return 宽
    End Function

    Protected Overrides Sub Dispose(disposing As Boolean)
        If disposing Then
            标题字体.Dispose()
            正文.Dispose()
            小字.Dispose()
            微字.Dispose()
            空字体.Dispose()
        End If
        MyBase.Dispose(disposing)
    End Sub
End Class

''' <summary>底部物理输出电平、节目响度与信号流。</summary>
Friend NotInheritable Class 声航电平卡
    Inherits Control

    Private ReadOnly 标题字体 As New Font("Microsoft YaHei UI", 11.0F, FontStyle.Bold)
    Private ReadOnly 正文字体 As New Font("Microsoft YaHei UI", 9.0F)
    Private ReadOnly 小字 As New Font("Microsoft YaHei UI", 8.0F)
    Private ReadOnly 微字 As New Font("Microsoft YaHei UI", 7.5F)
    Private ReadOnly 数值字体 As New Font("Consolas", 10.5F, FontStyle.Bold)

    Private _场景 As 声航场景
    Private _快照 As New 声航监听快照()
    Private _有快照 As Boolean

    Friend Sub New()
        DoubleBuffered = True
        BackColor = Color.FromArgb(10, 13, 18)
        SetStyle(ControlStyles.ResizeRedraw Or ControlStyles.OptimizedDoubleBuffer Or
                 ControlStyles.AllPaintingInWmPaint Or ControlStyles.UserPaint, True)
    End Sub

    Friend Sub 同步(场景 As 声航场景, 快照 As 声航监听快照, 有快照 As Boolean)
        _场景 = 场景
        _快照 = 快照
        _有快照 = 有快照
        Invalidate()
    End Sub

    Friend Sub 更新测量(快照 As 声航监听快照, 有快照 As Boolean)
        _快照 = 快照
        _有快照 = 有快照
        Invalidate()
    End Sub

    Protected Overrides Sub OnPaint(e As PaintEventArgs)
        MyBase.OnPaint(e)
        Dim g = e.Graphics
        g.SmoothingMode = SmoothingMode.AntiAlias
        g.TextRenderingHint = TextRenderingHint.ClearTypeGridFit
        g.Clear(BackColor)
        Dim 卡 = New RectangleF(0, 0, ClientSize.Width - 1, ClientSize.Height - 1)
        填充圆角(g, 卡, 12, 卡背景)
        描边圆角(g, 卡, 12, 边线, 1)

        Dim 节目数 = 声航扬声器布局.节目声道数(_场景, _快照)
        Dim 槽 = 声航扬声器布局.生成(_快照.channelMask, 节目数, _场景, _快照)
        Dim 输出数 = If(_有快照, CInt(_快照.channels), 0)
        Dim 有逐路 = _有快照 AndAlso 输出数 > 0 AndAlso 输出数 = 节目数

        g.DrawString("物理输出", 标题字体, New SolidBrush(文字), 18, 12)
        Dim 格式 = If(Not _有快照, "等待 PCM",
            If(_快照.route = 2UI, "编码直通 · 监听不可用",
            $"PCM {输出数}ch · {_快照.sampleRate / 1000.0:0.#} kHz"))
        Dim 格式宽 = g.MeasureString(格式, 正文字体).Width
        g.DrawString(格式, 正文字体, New SolidBrush(If(_有快照 AndAlso _快照.route = 1UI, 青, 次要)),
            ClientSize.Width - 18 - 格式宽, 17)

        Dim 左宽 = Math.Max(420.0F, ClientSize.Width * 0.64F)
        Dim 表区 = New RectangleF(18, 45, 左宽 - 28, ClientSize.Height - 58)
        If 槽.Count > 0 Then
            绘制电平表(g, 槽, 表区, 节目数, 输出数, 有逐路)
        Else
            g.DrawString("等待节目声床或物理输出。", 正文字体, New SolidBrush(次要), 18, 66)
        End If

        Dim 右X = 左宽 + 8
        Dim 右宽 = ClientSize.Width - 右X - 18
        If 右宽 > 180 Then
            Dim 响度卡 = New RectangleF(右X, 44, 右宽, 62)
            填充圆角(g, 响度卡, 8, 卡背景二)
            g.DrawString("节目响度", 小字, New SolidBrush(次要), 响度卡.X + 10, 响度卡.Y + 6)
            Dim 有响度 = _有快照 AndAlso _快照.programmeChannels > 0UI
            Dim 值 = If(有响度, $"M {读数(_快照.momentary)}   S {读数(_快照.shortTerm)}   I {读数(_快照.integrated)} LUFS", "M —   S —   I — LUFS")
            g.DrawString(值, 数值字体, New SolidBrush(If(有响度, 青, 次要)), 响度卡.X + 10, 响度卡.Y + 24)
            Dim 副 = If(有响度, $"LRA {读数(_快照.rangeLu)} LU   TP {读数(_快照.maxTruePeak)} dBTP", "LRA —   TP —")
            g.DrawString(副, 微字, New SolidBrush(次要), 响度卡.X + 10, 响度卡.Y + 44)

            Dim 流卡 = New RectangleF(右X, 114, 右宽, ClientSize.Height - 128)
            填充圆角(g, 流卡, 8, 卡背景二)
            g.DrawString("信号流", 小字, New SolidBrush(次要), 流卡.X + 10, 流卡.Y + 6)
            绘制信号流(g, 流卡, 节目数, 输出数)
        End If
    End Sub

    Private Sub 绘制电平表(g As Graphics, 槽 As List(Of 声航布局槽位), 区 As RectangleF,
                            节目数 As Integer, 输出数 As Integer, 有逐路 As Boolean)
        If 有逐路 Then
            Dim 高度槽 = 槽.Where(Function(x) x.高度层).ToList()
            Dim 床槽 = 槽.Where(Function(x) Not x.高度层).ToList()
            If 高度槽.Count > 0 AndAlso 床槽.Count > 0 Then
                Dim 上区 = New RectangleF(区.X, 区.Y, 区.Width, 42)
                Dim 下区 = New RectangleF(区.X, 区.Y + 48, 区.Width, 区.Height - 48)
                绘制一组(g, 高度槽, 上区, "HEIGHT", True, True)
                绘制一组(g, 床槽, 下区, "BED", True, False)
            Else
                绘制一组(g, 槽, 区, "OUTPUT", True, False)
            End If
            g.DrawString("实时物理峰值", 微字, New SolidBrush(次要), 区.X + 2, 区.Bottom - 12)
            Return
        End If

        If 输出数 > 0 Then
            Dim 物理槽 = 声航扬声器布局.生成(_快照.channelMask, 输出数, Nothing, _快照)
            Dim 物理宽 = Math.Min(区.Width * 0.38F, 300.0F)
            绘制一组(g, 物理槽, New RectangleF(区.X, 区.Y, 物理宽, 区.Height),
                $"物理输出 {输出数}ch", True, False)
            Dim 布局区 = New RectangleF(区.X + 物理宽 + 18, 区.Y, 区.Width - 物理宽 - 18, 区.Height)
            绘制节目布局(g, 槽, 布局区, 节目数, 输出数)
            Return
        End If

        绘制一组(g, 槽, 区, "节目布局", False, False)
        g.DrawString($"节目 {节目数}ch · 输出 {输出数}ch", 微字, New SolidBrush(琥), 区.X + 2, 区.Bottom - 12)
    End Sub

    Private Sub 绘制节目布局(g As Graphics, 槽 As List(Of 声航布局槽位), 区 As RectangleF,
                              节目数 As Integer, 输出数 As Integer)
        If 区.Width < 160 Then Return
        g.DrawString($"节目声床 {节目数}ch · 下混到 {输出数}ch", 小字, New SolidBrush(次要), 区.X, 区.Y + 2)
        Dim 间距 = 8.0F
        Dim 数 = Math.Min(6, 槽.Count)
        If 数 = 0 Then Return
        Dim 芯宽 = Math.Min(96.0F, (区.Width - 间距 * (数 - 1)) / 数)
        Dim 芯高 = 28.0F
        For i = 0 To 数 - 1
            Dim 项 = 槽(i)
            Dim x = 区.X + i * (芯宽 + 间距)
            Dim y = 区.Y + 30
            Dim 矩形 = New RectangleF(x, y, 芯宽, 芯高)
            填充圆角(g, 矩形, 5, Color.FromArgb(20, 32, 42))
            描边圆角(g, 矩形, 5, Color.FromArgb(50, 70, 86), 1)
            Using sf As New StringFormat With {.Alignment = StringAlignment.Center, .LineAlignment = StringAlignment.Center}
                g.DrawString(项.名称, 小字, New SolidBrush(文字), 矩形, sf)
            End Using
        Next
        Dim 更多 = If(槽.Count > 数, $"  +{槽.Count - 数}", "")
        g.DrawString($"共 {节目数} 路节目声床{更多}；当前物理端点只暴露 {输出数}ch，逐路电平不可用。",
            微字, New SolidBrush(次要), 区.X, 区.Y + 66)
    End Sub

    Private Sub 绘制一组(g As Graphics, 槽 As List(Of 声航布局槽位), 区 As RectangleF,
                          组名 As String, 有逐路 As Boolean, 高度组 As Boolean)
        Dim 数 = 槽.Count
        If 数 = 0 Then Return
        If 区.Height < 30 Then Return
        Dim 间距 = Math.Min(14.0F, 区.Width / (数 * 8.0F))
        Dim 条宽 = Math.Min(44.0F, (区.Width - 间距 * (数 - 1)) / 数)
        条宽 = Math.Max(10.0F, 条宽)
        Dim 总宽 = 条宽 * 数 + 间距 * (数 - 1)
        Dim 起X = 区.X + Math.Max(0.0F, (区.Width - 总宽) / 2.0F)
        Dim 顶 = 区.Y + 12.0F
        Dim 底 = 区.Bottom - 16.0F
        If 底 - 顶 < 20 Then 底 = 顶 + 20

        g.DrawString(组名, 微字, New SolidBrush(If(高度组, 蓝, 次要)), 区.X, 区.Y - 1)
        For i = 0 To 数 - 1
            Dim 项 = 槽(i)
            Dim x = 起X + i * (条宽 + 间距)
            Dim db = -120.0F
            If 有逐路 AndAlso 项.索引 < _快照.peak.Length AndAlso 项.索引 < CInt(_快照.channels) Then
                db = 线性分贝(_快照.peak(项.索引))
            End If
            Dim 色 = If(有逐路, 电平颜色(db), Color.FromArgb(62, 74, 88))
            Dim 轨 = New RectangleF(x, 顶, 条宽, 底 - 顶)
            Using 刷 As New SolidBrush(Color.FromArgb(28, 36, 46))
                g.FillRectangle(刷, 轨)
            End Using
            If 有逐路 Then
                Dim 比例 = Math.Clamp((db + 60.0F) / 60.0F, 0.0F, 1.0F)
                Dim 填 = New RectangleF(轨.X, 轨.Bottom - 轨.Height * 比例, 轨.Width, 轨.Height * 比例)
                Using 刷 As New SolidBrush(色)
                    g.FillRectangle(刷, 填)
                End Using
            End If
            ' 刻度
            Using 笔 As New Pen(Color.FromArgb(18, 255, 255, 255), 1)
                For Each t In {-12.0F, -24.0F, -36.0F, -48.0F}
                    Dim 比例 = Math.Clamp((t + 60.0F) / 60.0F, 0.0F, 1.0F)
                    Dim yy = 轨.Bottom - 轨.Height * 比例
                    g.DrawLine(笔, 轨.X, yy, 轨.Right, yy)
                Next
            End Using
            Using sf As New StringFormat With {.Alignment = StringAlignment.Center, .LineAlignment = StringAlignment.Center}
                g.DrawString(项.名称, 微字, New SolidBrush(If(项.高度层, 蓝, 文字)),
                    New RectangleF(x - 4, 区.Y - 1, 条宽 + 8, 13), sf)
                g.DrawString(If(有逐路, 分贝文本(db), "—"), 微字, New SolidBrush(色),
                    New RectangleF(x - 4, 底 + 1, 条宽 + 8, 12), sf)
            End Using
        Next
    End Sub

    Private Sub 绘制信号流(g As Graphics, 卡 As RectangleF, 节目数 As Integer, 输出数 As Integer)
        Dim y = 卡.Y + 25
        Dim x = 卡.X + 10
        Dim 节目 = $"{若(节目数)}ch"
        Dim 监听 = If(节目数 = 输出数, "直通", "下混")
        Dim 输出 = $"{若(输出数)}ch"
        x = 绘制流芯片(g, x, y, 节目, 次要)
        x = 绘制箭头(g, x, y, 卡.Right - 10)
        x = 绘制流芯片(g, x, y, 监听, If(节目数 = 输出数, 青, 琥))
        x = 绘制箭头(g, x, y, 卡.Right - 10)
        x = 绘制流芯片(g, x, y, 输出, 青)
        Dim 副1 = If(_有快照 AndAlso 节目数 > 0 AndAlso 输出数 > 0,
            $"{_快照.programmeRate / 1000.0:0.#} kHz → {_快照.sampleRate / 1000.0:0.#} kHz · 线性 PCM", "等待输出")
        g.DrawString(副1, 微字, New SolidBrush(次要), 卡.X + 10, y + 27)
        Dim 副2 = 接线建议(输出数)
        g.DrawString(副2, 微字, New SolidBrush(If(输出数 > 8, 琥, 次要)), 卡.X + 10, y + 43)
    End Sub

    Private Function 绘制流芯片(g As Graphics, x As Single, y As Single, 文本 As String, 色 As Color) As Single
        Dim 宽 = g.MeasureString(文本, 小字).Width + 14
        Dim 矩形 = New RectangleF(x, y, 宽, 22)
        填充圆角(g, 矩形, 5, Color.FromArgb(22, 色))
        描边圆角(g, 矩形, 5, Color.FromArgb(90, 色), 1)
        Using sf As New StringFormat With {.Alignment = StringAlignment.Center, .LineAlignment = StringAlignment.Center}
            g.DrawString(文本, 小字, New SolidBrush(色), 矩形, sf)
        End Using
        Return 矩形.Right
    End Function

    Private Function 绘制箭头(g As Graphics, x As Single, y As Single, 最大 As Single) As Single
        If x + 24 > 最大 Then Return x
        Using 笔 As New Pen(次要, 1)
            g.DrawLine(笔, x + 4, y + 11, x + 18, y + 11)
            g.DrawLine(笔, x + 14, y + 7, x + 18, y + 11)
            g.DrawLine(笔, x + 14, y + 15, x + 18, y + 11)
        End Using
        Return x + 24
    End Function

    Private Shared Function 若(数 As Integer) As String
        Return If(数 > 0, 数.ToString(), "—")
    End Function

    Private Shared Function 读数(值 As Single) As String
        Return If(Single.IsFinite(值) AndAlso 值 > -120.0F, 值.ToString("0.0"), "—")
    End Function

    Friend Shared Function 接线建议(输出数 As Integer) As String
        Select Case 输出数
            Case 0 : Return "未连接多声道端点"
            Case 1, 2 : Return "2ch PCM 下混；接 AVR 请选 6ch/8ch 端点"
            Case 3, 4, 5, 6, 7, 8 : Return $"HDMI → AVR：{输出数}ch PCM 直通"
            Case Else : Return "普通 HDMI 最高 8ch PCM；12ch 需 ASIO/Dante 或 Atmos 位流"
        End Select
    End Function

    Protected Overrides Sub Dispose(disposing As Boolean)
        If disposing Then
            标题字体.Dispose()
            正文字体.Dispose()
            小字.Dispose()
            微字.Dispose()
            数值字体.Dispose()
        End If
        MyBase.Dispose(disposing)
    End Sub
End Class

''' <summary>右栏输出链路：节目、监听、输出、处理与安全状态。</summary>
Friend NotInheritable Class 声航链路栏
    Inherits Control

    Private ReadOnly 标题字体 As New Font("Microsoft YaHei UI", 11.0F, FontStyle.Bold)
    Private ReadOnly 正文字体 As New Font("Microsoft YaHei UI", 8.8F)
    Private ReadOnly 小字 As New Font("Microsoft YaHei UI", 8.0F)
    Private ReadOnly 微字 As New Font("Microsoft YaHei UI", 7.3F)

    Private _场景 As 声航场景
    Private _快照 As New 声航监听快照()
    Private _有快照 As Boolean

    Friend Sub New()
        DoubleBuffered = True
        BackColor = Color.FromArgb(10, 13, 18)
        SetStyle(ControlStyles.ResizeRedraw Or ControlStyles.OptimizedDoubleBuffer Or
                 ControlStyles.AllPaintingInWmPaint Or ControlStyles.UserPaint, True)
    End Sub

    Friend Sub 同步(场景 As 声航场景, 快照 As 声航监听快照, 有快照 As Boolean)
        _场景 = 场景
        _快照 = 快照
        _有快照 = 有快照
        Invalidate()
    End Sub

    Friend Sub 更新测量(快照 As 声航监听快照, 有快照 As Boolean)
        _快照 = 快照
        _有快照 = 有快照
        Invalidate()
    End Sub

    Protected Overrides Sub OnPaint(e As PaintEventArgs)
        MyBase.OnPaint(e)
        Dim g = e.Graphics
        g.SmoothingMode = SmoothingMode.AntiAlias
        g.TextRenderingHint = TextRenderingHint.ClearTypeGridFit
        g.Clear(BackColor)
        Dim 卡 = New RectangleF(0, 0, ClientSize.Width - 1, ClientSize.Height - 1)
        填充圆角(g, 卡, 12, 卡背景)
        描边圆角(g, 卡, 12, 边线, 1)

        Dim x = 18.0F
        Dim y = 14.0F
        g.DrawString("输出链路", 标题字体, New SolidBrush(文字), x, y)
        y += 28

        Dim 路由 = If(_场景 Is Nothing, 声航路由.锁定, _场景.路由)
        Dim 节目 = If(_有快照 AndAlso _快照.programmeChannels > 0UI,
            $"{_快照.programmeChannels}ch · {_快照.programmeRate / 1000.0:0.#} kHz", "—")
        Dim 监听 = If(_有快照 AndAlso _快照.channels > 0UI,
            $"{_快照.channels}ch · {_快照.sampleRate / 1000.0:0.#} kHz", "—")
        Dim 输出 = If(_有快照 AndAlso _快照.channels > 0UI,
            $"PCM {_快照.channels}ch · {If(_快照.route = 1UI, "监听处理", "直通")}", "—")
        y = 绘制行(g, x, y, "节目", 节目)
        y = 绘制行(g, x, y, "监听", 监听)
        y = 绘制行(g, x, y, "输出", 输出)
        If 路由 <> 声航路由.内核原生 Then
            y = 绘制行(g, x, y, "路由", 路由文本(路由), 路由颜色(路由))
        End If

        y = 绘制分隔(g, x, y + 4, ClientSize.Width - 18)
        g.DrawString("监听处理", 小字, New SolidBrush(次要), x, y)
        y += 22
        Dim 处理 As New List(Of String)
        If _有快照 Then
            If _快照.dimDb < 0 Then 处理.Add($"DIM {_快照.dimDb:0.#} dB")
            If _快照.cut <> 0UI Then 处理.Add("CUT")
            If _快照.mode <> 0UI Then 处理.Add(If(_快照.mode = 6UI, "Mono", $"模式 {_快照.mode}"))
            Dim 独 = BitOperations.PopCount(_快照.soloMask)
            Dim 静 = BitOperations.PopCount(_快照.muteMask)
            If 独 > 0 Then 处理.Add($"S {独}")
            If 静 > 0 Then 处理.Add($"M {静}")
            If _快照.testing <> 0UI Then 处理.Add("测试中")
        End If
        If 处理.Count = 0 Then 处理.Add(If(_有快照, "正常", "—"))
        y = 绘制芯片流(g, x, y, ClientSize.Width - 18, 处理, 青)

        y = 绘制分隔(g, x, y + 6, ClientSize.Width - 18)
        g.DrawString("安全状态", 小字, New SolidBrush(次要), x, y)
        y += 22
        Dim 运行 = If(Not _有快照, "—", If(_快照.running <> 0UI, "运行中", "等待输出"))
        Dim 运行色 = If(Not _有快照, 次要, If(_快照.running <> 0UI, 青, 琥))
        y = 绘制行(g, x, y, "时钟", $"{运行} · {(If(_有快照, "请求 " & _快照.requestId & " / 回执 " & _快照.appliedRequest, "—"))}", 运行色)
        Dim 削波 = If(_有快照, _快照.clips.ToString(), "—")
        y = 绘制行(g, x, y, "削波", 削波, If(_有快照 AndAlso _快照.clips > 0UI, 红, 次要))
        If _有快照 AndAlso _快照.设备键.Length > 0 Then
            Dim 键 = _快照.设备键
            y = 绘制行(g, x, y, "端点", "…" & 键.Substring(Math.Max(0, 键.Length - 8)), 次要)
        End If

        Dim 剩余 = ClientSize.Height - y - 14
        If 剩余 > 58 Then
            y = 绘制分隔(g, x, y + 4, ClientSize.Width - 18)
            g.DrawString("接线提示", 小字, New SolidBrush(次要), x, y)
            y += 22
            Dim 提示 = 声航电平卡.接线建议(If(_有快照, CInt(_快照.channels), 0))
            y = 绘制自动换行(g, 提示, 正文字体, If(CInt(_快照.channels) > 8, 琥, 文字), x, y, ClientSize.Width - 36, 18)
        End If

        If 剩余 > 130 AndAlso 路由 = 声航路由.内核原生 AndAlso
            (_场景 Is Nothing OrElse Not _场景.可编辑IAMF增益) Then
            y = 绘制分隔(g, x, y + 8, ClientSize.Width - 18)
            g.DrawString("专业接入", 小字, New SolidBrush(次要), x, y)
            y += 22
            y = 绘制自动换行(g, "DAW / NLE：导出多声道 WAV 或 ADM，3FP 只做最终听检。", 正文字体, 文字, x, y, ClientSize.Width - 36, 17)
            y = 绘制自动换行(g, "实时：ASIO + VoiceMeeter / Dante；测量：REW 独立链路。", 正文字体, 文字, x, y, ClientSize.Width - 36, 17)
        End If
    End Sub

    Private Function 绘制行(g As Graphics, x As Single, y As Single, 名称 As String, 值 As String, Optional 色 As Color = Nothing) As Single
        If 色 = Color.Empty Then 色 = 文字
        g.DrawString(名称, 小字, New SolidBrush(次要), x, y + 2)
        Dim 值宽 = g.MeasureString(值, 正文字体).Width
        g.DrawString(值, 正文字体, New SolidBrush(色), ClientSize.Width - 18 - 值宽, y)
        Return y + 24
    End Function

    Private Function 绘制分隔(g As Graphics, x As Single, y As Single, 右 As Single) As Single
        Using 笔 As New Pen(Color.FromArgb(32, 44, 56), 1)
            g.DrawLine(笔, x, y, 右, y)
        End Using
        Return y + 10
    End Function

    Private Function 绘制芯片流(g As Graphics, x As Single, y As Single, 右 As Single,
                                项 As List(Of String), 色 As Color) As Single
        Dim 当前X = x
        Dim 当前Y = y
        For Each 文本 In 项
            Dim 宽 = g.MeasureString(文本, 微字).Width + 14
            If 当前X + 宽 > 右 Then
                当前X = x
                当前Y += 26
            End If
            Dim 矩形 = New RectangleF(当前X, 当前Y, 宽, 21)
            填充圆角(g, 矩形, 5, Color.FromArgb(22, 色))
            描边圆角(g, 矩形, 5, Color.FromArgb(80, 色), 1)
            Using sf As New StringFormat With {.Alignment = StringAlignment.Center, .LineAlignment = StringAlignment.Center}
                g.DrawString(文本, 微字, New SolidBrush(色), 矩形, sf)
            End Using
            当前X = 矩形.Right + 5
        Next
        Return 当前Y + 26
    End Function

    Private Function 绘制自动换行(g As Graphics, 文本 As String, 字体 As Font, 色 As Color,
                                  x As Single, y As Single, 宽 As Single, 行高 As Single) As Single
        Using sf As New StringFormat With {.FormatFlags = StringFormatFlags.LineLimit, .Trimming = StringTrimming.EllipsisCharacter}
            Dim 大小 = g.MeasureString(文本, 字体, CInt(宽), sf)
            g.DrawString(文本, 字体, New SolidBrush(色), New RectangleF(x, y, 宽, 大小.Height + 4), sf)
            Return y + Math.Max(行高, 大小.Height + 4)
        End Using
    End Function

    Protected Overrides Sub Dispose(disposing As Boolean)
        If disposing Then
            标题字体.Dispose()
            正文字体.Dispose()
            小字.Dispose()
            微字.Dispose()
        End If
        MyBase.Dispose(disposing)
    End Sub
End Class
