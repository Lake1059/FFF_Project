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
    ' This host is deliberately a WinForms Panel: its child table uses the
    ' custom scene page's device-pixel layout contract. Styling it as a
    ' ModernPanel would reinterpret Bounds as logical units and double-scale
    ' the drawer at 150% DPI. Surrounding controls still use LakeUI.
    Friend ReadOnly 元素宿主 As New Panel()

    Private Shared ReadOnly 页背景 As Color = 声航界面主题.背景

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
        If 舞台 Is Nothing OrElse 链路栏 Is Nothing OrElse 电平卡 Is Nothing OrElse 元素宿主 Is Nothing Then Return
        Dim w = ClientSize.Width
        Dim h = ClientSize.Height
        If w < 40 OrElse h < 40 Then Return
        Dim 缩放 = DeviceDpi / 96.0F
        Dim 边距 = 缩放像素(12, 缩放)
        Dim 间距 = 缩放像素(10, 缩放)
        Dim 栏宽 = Math.Clamp(CInt(w * 0.27F), 缩放像素(250, 缩放), 缩放像素(372, 缩放))
        ' 最小窗体也必须给右栏和底部测量卡留下真实空间；电平卡在窄高窗口
        ' 降低到可读的紧凑高度，避免右栏最小高度把舞台/底栏顶出页面。
        Dim 底高 = Math.Clamp(CInt(h * 0.30F), 缩放像素(150, 缩放), 缩放像素(240, 缩放))
        Dim 舞台宽 = Math.Max(缩放像素(200, 缩放), w - 边距 * 2 - 栏宽 - 间距)
        Dim 舞台高 = Math.Max(缩放像素(150, 缩放), h - 边距 * 2 - 底高 - 间距)
        舞台.Bounds = New Rectangle(边距, 边距, 舞台宽, 舞台高)
        Dim 右X = 边距 + 舞台宽 + 间距
        If 元素宿主.Visible Then
            Dim 可用右高 = Math.Max(1, 舞台高 - 间距)
            Dim 链最小 = 缩放像素(96, 缩放)
            Dim 抽屉最小 = 缩放像素(132, 缩放)
            Dim 抽屉高 = Math.Clamp(CInt(舞台高 * 0.51F), 抽屉最小, 缩放像素(255, 缩放))
            If 可用右高 >= 链最小 + 抽屉最小 Then
                抽屉高 = Math.Min(抽屉高, 可用右高 - 链最小)
            Else
                ' 极窄窗口下仍保持两个独立卡片，不把任一 Bounds 推到舞台/底栏之外；
                ' 元素宿主启用滚动，链路栏则只绘制其可见安全摘要。
                抽屉高 = Math.Max(1, 按比例取整(可用右高, 0.58F))
            End If
            Dim 链高 = Math.Max(1, 可用右高 - 抽屉高)
            链路栏.Bounds = New Rectangle(右X, 边距, 栏宽, 链高)
            元素宿主.Bounds = New Rectangle(右X, 边距 + 链高 + 间距, 栏宽, 抽屉高)
        Else
            链路栏.Bounds = New Rectangle(右X, 边距, 栏宽, 舞台高)
            元素宿主.Bounds = Rectangle.Empty
        End If
        电平卡.Bounds = New Rectangle(边距, 边距 + 舞台高 + 间距, w - 边距 * 2, 底高)
        调整元素宿主滚动布局(缩放)
    End Sub

    Private Shared Function 缩放像素(值 As Integer, 比例 As Single) As Integer
        Return Math.Max(1, CInt(Math.Round(值 * Math.Max(1.0F, 比例))))
    End Function

    Private Shared Function 按比例取整(值 As Integer, 比例 As Single) As Integer
        Return Math.Max(1, CInt(Math.Round(值 * Math.Clamp(比例, 0.1F, 0.9F))))
    End Function

    Private Sub 调整元素宿主滚动布局(比例 As Single)
        If Not 元素宿主.Visible OrElse 元素宿主.Controls.Count = 0 Then Return
        Dim 布局 = TryCast(元素宿主.Controls(0), TableLayoutPanel)
        If 布局 Is Nothing Then Return
        ' 让宿主本身负责滚动；内部表格保持完整高度，避免固定行被压扁后
        ' 交互控件互相覆盖。布局表只在宿主内部滚动，不改变页面卡片 Bounds。
        元素宿主.AutoScroll = True
        布局.Dock = DockStyle.Top
        布局.AutoSize = False
        布局.Width = Math.Max(1, 元素宿主.ClientSize.Width - SystemInformation.VerticalScrollBarWidth)
        布局.Height = Math.Max(缩放像素(250, 比例), 元素宿主.ClientSize.Height)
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
    Public 仰角 As Single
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

        ' native 提供布局表时直接采用它的名称、角度与高度标志；
        ' 下面的掩码/数量分支只服务旧内核或离线场景。
        If 场景 IsNot Nothing AndAlso 场景.扬声器列表.Count = 数量 Then
            For Each 扬声器 In 场景.扬声器列表
                Dim 项 As New 声航布局槽位 With {
                    .索引 = 结果.Count,
                    .名称 = 扬声器.名称,
                    .角度 = 扬声器.方位角,
                    .仰角 = 扬声器.仰角,
                    .高度层 = 扬声器.高度层,
                    .半径比例 = CSng(Math.Sqrt(
                        CDbl(扬声器.位置X) * 扬声器.位置X +
                        CDbl(扬声器.位置Z) * 扬声器.位置Z))
                }
                项.低音 = String.Equals(项.名称, "LFE", StringComparison.OrdinalIgnoreCase) OrElse
                    String.Equals(项.名称, "LFE2", StringComparison.OrdinalIgnoreCase)
                If 项.低音 Then 项.半径比例 = 1.02F
                结果.Add(项)
            Next
            Return 结果
        End If

        Dim 使用掩码 = 掩码 <> 0UI AndAlso BitOperations.PopCount(掩码) = 数量
        If 使用掩码 Then
            ' 有独立侧声道（SL/SR）时按 7.1 的 135° 后环绕摆放；
            ' 只有 BL/BR 的 5.x 布局使用 115°。这样与 native
            ' SpeakerPosition(id, layout) 的分布局几何一致。
            Dim 有侧声道 = (掩码 And (&H200UI Or &H400UI)) <> 0UI
            Dim 剩余 = 掩码
            Dim 索引 = 0
            While 剩余 <> 0UI AndAlso 索引 < 数量
                Dim 位 = 剩余 And (剩余 Xor (剩余 - 1UI))
                结果.Add(位槽(位, 索引, 有侧声道))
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

    Private Function 位槽(位 As UInteger, 索引 As Integer, 有侧声道 As Boolean) As 声航布局槽位
        Dim 项 As New 声航布局槽位 With {.索引 = 索引, .位 = 位}
        Select Case 位
            Case 1UI : 项.名称 = "FL" : 项.角度 = -30.0F : 项.半径比例 = 0.866F
            Case 2UI : 项.名称 = "FR" : 项.角度 = 30.0F : 项.半径比例 = 0.866F
            Case 4UI : 项.名称 = "FC" : 项.角度 = 0.0F : 项.半径比例 = 1.0F
            Case 8UI : 项.名称 = "LFE" : 项.角度 = 180.0F : 项.半径比例 = 1.02F : 项.低音 = True
            Case &H10UI : 项.名称 = "BL" : 项.角度 = If(有侧声道, -135.0F, -115.0F) : 项.半径比例 = 1.0F
            Case &H20UI : 项.名称 = "BR" : 项.角度 = If(有侧声道, 135.0F, 115.0F) : 项.半径比例 = 1.0F
            Case &H40UI : 项.名称 = "FLC" : 项.角度 = -18.0F : 项.半径比例 = 0.95F
            Case &H80UI : 项.名称 = "FRC" : 项.角度 = 18.0F : 项.半径比例 = 0.95F
            Case &H100UI : 项.名称 = "BC" : 项.角度 = 180.0F : 项.半径比例 = 1.0F
            Case &H200UI : 项.名称 = "SL" : 项.角度 = -90.0F : 项.半径比例 = 1.0F
            Case &H400UI : 项.名称 = "SR" : 项.角度 = 90.0F : 项.半径比例 = 1.0F
            Case &H800UI : 项.名称 = "TC" : 项.角度 = 0.0F : 项.半径比例 = 0.50F : 项.高度层 = True : 项.仰角 = 45.0F
            Case &H1000UI : 项.名称 = "TFL" : 项.角度 = -45.0F : 项.半径比例 = 0.54F : 项.高度层 = True : 项.仰角 = 45.0F
            Case &H2000UI : 项.名称 = "TFC" : 项.角度 = 0.0F : 项.半径比例 = 0.44F : 项.高度层 = True : 项.仰角 = 45.0F
            Case &H4000UI : 项.名称 = "TFR" : 项.角度 = 45.0F : 项.半径比例 = 0.54F : 项.高度层 = True : 项.仰角 = 45.0F
            Case &H8000UI : 项.名称 = "TBL" : 项.角度 = -135.0F : 项.半径比例 = 0.54F : 项.高度层 = True : 项.仰角 = 45.0F
            Case &H10000UI : 项.名称 = "TBC" : 项.角度 = 180.0F : 项.半径比例 = 0.48F : 项.高度层 = True : 项.仰角 = 45.0F
            Case &H20000UI : 项.名称 = "TBR" : 项.角度 = 135.0F : 项.半径比例 = 0.54F : 项.高度层 = True : 项.仰角 = 45.0F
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
                                  -45.0F, 45.0F, -135.0F, 135.0F, 0.0F, 180.0F, -18.0F, 18.0F}
        ' 无掩码时只能按数量推断：5.x/5.1.4 用 115°，7.1/7.1.4/9.1.6 用 135°。
        Dim 后环绕 = If(数量 <= 6 OrElse 数量 = 10, 115.0F, 135.0F)
        Dim 项 As New 声航布局槽位 With {.索引 = 索引}
        If 数量 = 1 Then
            项.名称 = "FC" : 项.角度 = 0.0F : 项.半径比例 = 0.86F
            Return 项
        End If
        If 数量 = 2 Then
            项.名称 = If(索引 = 0, "FL", "FR")
            项.角度 = If(索引 = 0, -30.0F, 30.0F)
            项.半径比例 = 0.866F
            Return 项
        End If
        If 索引 < 名称表.Length AndAlso (数量 <= 8 OrElse 索引 < 12) Then
            项.名称 = 名称表(索引)
            项.角度 = 角度表(索引)
            If 项.名称 = "BL" Then 项.角度 = -后环绕
            If 项.名称 = "BR" Then 项.角度 = 后环绕
            项.高度层 = 索引 >= 8 AndAlso 索引 < 12
            If 项.高度层 Then 项.半径比例 = 0.54F : 项.仰角 = 45.0F
            If 项.名称 = "LFE" Then 项.低音 = True : 项.半径比例 = 1.02F
            If 项.名称 = "FC" Then 项.半径比例 = 1.0F
            If 项.名称 = "BL" OrElse 项.名称 = "BR" OrElse
               项.名称 = "SL" OrElse 项.名称 = "SR" Then 项.半径比例 = 1.0F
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
    Friend ReadOnly 卡背景 As Color = 声航界面主题.表面
    Friend ReadOnly 卡背景二 As Color = 声航界面主题.表面二
    Friend ReadOnly 边线 As Color = 声航界面主题.边线
    Friend ReadOnly 文字 As Color = 声航界面主题.正文
    Friend ReadOnly 次要 As Color = 声航界面主题.次要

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
            Case Else : Return "场景不可用"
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

''' <summary>深色右键菜单配色，跟随场景页而不是系统浅色主题。</summary>
Friend Class 视图菜单配色
    Inherits ProfessionalColorTable

    Public Overrides ReadOnly Property ToolStripDropDownBackground As Color
        Get
            Return 卡背景
        End Get
    End Property

    Public Overrides ReadOnly Property MenuItemSelected As Color
        Get
            Return Color.FromArgb(32, 46, 60)
        End Get
    End Property

    Public Overrides ReadOnly Property MenuItemSelectedGradientBegin As Color
        Get
            Return Color.FromArgb(32, 46, 60)
        End Get
    End Property

    Public Overrides ReadOnly Property MenuItemSelectedGradientEnd As Color
        Get
            Return Color.FromArgb(32, 46, 60)
        End Get
    End Property

    Public Overrides ReadOnly Property MenuItemPressedGradientBegin As Color
        Get
            Return Color.FromArgb(24, 36, 48)
        End Get
    End Property

    Public Overrides ReadOnly Property MenuItemPressedGradientEnd As Color
        Get
            Return Color.FromArgb(24, 36, 48)
        End Get
    End Property

    Public Overrides ReadOnly Property SeparatorDark As Color
        Get
            Return Color.FromArgb(38, 52, 66)
        End Get
    End Property

    Public Overrides ReadOnly Property SeparatorLight As Color
        Get
            Return Color.FromArgb(20, 28, 36)
        End Get
    End Property
End Class

''' <summary>空间舞台视图：平面用于校准，三维用于对象与高度层定位。</summary>
Friend Enum 声航视图模式
    平面 = 0
    三维 = 1
End Enum

''' <summary>透视投影后的屏幕点；深度按视空间 W 保存，数值越大越远。</summary>
Friend Structure 声航投影点
    Public 有效 As Boolean
    Public X, Y As Single
    Public 深度 As Single
End Structure

''' <summary>三维相机：偏航/俯仰为度，距离为米，目标为听者耳高附近的房间中心。</summary>
Friend Structure 声航相机状态
    Public 偏航 As Single
    Public 俯仰 As Single
    Public 距离 As Single
    Public 目标 As Vector3
End Structure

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

    Private _视图 As 声航视图模式 = 声航视图模式.三维
    Private _相机 As New 声航相机状态 With {
        .偏航 = 18.0F, .俯仰 = 20.0F, .距离 = 9.0F, .目标 = New Vector3(0.0F, 1.2F, 0.0F)}
    Private _视图投影 As Matrix4x4 = Matrix4x4.Identity
    Private _视口 As RectangleF
    Private _拖拽中 As Boolean
    Private _拖拽起点 As Point
    Private _上次鼠标 As Point
    Private _拖拽距离 As Integer
    Private ReadOnly _视图菜单 As New LakeUI.ModernContextMenu()
    Private ReadOnly _三维标签 As New List(Of 三维标签项)()
    Private _三维障碍 As New List(Of RectangleF)()
    Private _视图按钮 As RectangleF
    Private _命中半径 As Single = 22.0F

    Private NotInheritable Class 三维标签项
        Public 文本 As String
        Public 子文本 As String
        Public 锚 As PointF
        Public 色 As Color
        Public 强调 As Boolean
        Public 优先 As Integer
        Public 放置 As RectangleF
    End Class
    Private ReadOnly _菜单三维 As New LakeUI.ModernContextMenu.ModernMenuItem("3D 视图")
    Private ReadOnly _菜单平面 As New LakeUI.ModernContextMenu.ModernMenuItem("平面视图")

    Friend Event 元素点击(标识 As UInteger)

    Private Shared ReadOnly 听者高度 As Single = 1.2F
    Private Shared ReadOnly 房间半宽 As Single = 3.8F
    Private Shared ReadOnly 房间前后 As Single = 4.0F
    Private Shared ReadOnly 房间顶 As Single = 2.8F

    Friend Sub New()
        DoubleBuffered = True
        BackColor = Color.FromArgb(24, 24, 24)
        SetStyle(ControlStyles.ResizeRedraw Or ControlStyles.OptimizedDoubleBuffer Or
                 ControlStyles.AllPaintingInWmPaint Or ControlStyles.UserPaint Or
                 ControlStyles.Selectable, True)
        TabStop = True
        构建视图菜单()
    End Sub

    Private Sub 构建视图菜单()
        声航界面主题.StyleMenu(_视图菜单)
        AddHandler _菜单三维.Click, Sub() 设置视图(声航视图模式.三维)
        AddHandler _菜单平面.Click, Sub() 设置视图(声航视图模式.平面)
        _视图菜单.Items.Add(_菜单三维)
        _视图菜单.Items.Add(_菜单平面)
        _视图菜单.Items.Add(New LakeUI.ModernContextMenu.ModernMenuItem With {.IsSeparator = True})
        AddHandler 添加预设菜单("俯视", 0.0F, 68.0F, 9.0F, New Vector3(0.0F, 1.2F, 0.0F)).Click,
            Sub() 设置相机(0.0F, 68.0F, 9.0F, New Vector3(0.0F, 1.2F, 0.0F))
        AddHandler 添加预设菜单("侧视", 90.0F, 18.0F, 9.0F, New Vector3(0.0F, 1.2F, 0.0F)).Click,
            Sub() 设置相机(90.0F, 18.0F, 9.0F, New Vector3(0.0F, 1.2F, 0.0F))
        AddHandler 添加预设菜单("听者视角", 0.0F, 5.0F, 3.2F, New Vector3(0.0F, 1.2F, 3.2F)).Click,
            Sub() 设置相机(0.0F, 5.0F, 3.2F, New Vector3(0.0F, 1.2F, 3.2F))
        _视图菜单.Items.Add(New LakeUI.ModernContextMenu.ModernMenuItem With {.IsSeparator = True})
        Dim 复位 = New LakeUI.ModernContextMenu.ModernMenuItem("复位视角")
        AddHandler 复位.Click, Sub() 设置相机(18.0F, 20.0F, 9.0F, New Vector3(0.0F, 1.2F, 0.0F))
        _视图菜单.Items.Add(复位)
        For Each 项 As LakeUI.ModernContextMenu.ModernMenuItem In _视图菜单.Items
            项.ForeColor = 文字
        Next
        更新菜单选中()
    End Sub

    Private Function 添加预设菜单(文本 As String, 偏航 As Single, 俯仰 As Single,
                                 距离 As Single, 目标 As Vector3) As LakeUI.ModernContextMenu.ModernMenuItem
        Dim 项 = New LakeUI.ModernContextMenu.ModernMenuItem(文本)
        _视图菜单.Items.Add(项)
        Return 项
    End Function

    Private Sub 更新菜单选中()
        _菜单三维.Checked = (_视图 = 声航视图模式.三维)
        _菜单平面.Checked = (_视图 = 声航视图模式.平面)
    End Sub

    Friend Sub 设置视图(视图 As 声航视图模式)
        _视图 = 视图
        更新菜单选中()
        Invalidate()
    End Sub

    Friend Sub 设置相机(偏航 As Single, 俯仰 As Single, 距离 As Single, 目标 As Vector3)
        _视图 = 声航视图模式.三维
        _相机.偏航 = 偏航
        _相机.俯仰 = 俯仰
        _相机.距离 = 距离
        _相机.目标 = 目标
        更新菜单选中()
        Invalidate()
    End Sub

    Protected Overrides Sub OnMouseDown(e As MouseEventArgs)
        MyBase.OnMouseDown(e)
        If e.Button = MouseButtons.Left Then
            Focus()
            _拖拽中 = True
            _拖拽起点 = e.Location
            _上次鼠标 = e.Location
            _拖拽距离 = 0
        End If
    End Sub

    Protected Overrides Sub OnMouseMove(e As MouseEventArgs)
        MyBase.OnMouseMove(e)
        If Not _拖拽中 Then Return
        Dim dx = e.X - _上次鼠标.X
        Dim dy = e.Y - _上次鼠标.Y
        _拖拽距离 += Math.Abs(dx) + Math.Abs(dy)
        _上次鼠标 = e.Location
        If _视图 <> 声航视图模式.三维 Then Return
        _相机.偏航 = (_相机.偏航 - dx * 0.35F) Mod 360.0F
        If _相机.偏航 < 0.0F Then _相机.偏航 += 360.0F
        _相机.俯仰 = Math.Clamp(_相机.俯仰 + dy * 0.28F, -15.0F, 80.0F)
        Invalidate()
    End Sub

    Protected Overrides Sub OnMouseUp(e As MouseEventArgs)
        MyBase.OnMouseUp(e)
        If e.Button = MouseButtons.Right Then
            _视图菜单.Show(Me, e.Location)
            Return
        End If
        If e.Button <> MouseButtons.Left Then Return
        Dim 是点击 = _拖拽中 AndAlso _拖拽距离 < 6
        _拖拽中 = False
        If _视图按钮.Width > 0 AndAlso _视图按钮.Contains(New PointF(e.X, e.Y)) Then
            设置视图(If(_视图 = 声航视图模式.三维, 声航视图模式.平面, 声航视图模式.三维))
            Return
        End If
        If 是点击 AndAlso _视图 = 声航视图模式.三维 Then 命中对象(e.Location)
    End Sub

    Protected Overrides Sub OnMouseDoubleClick(e As MouseEventArgs)
        MyBase.OnMouseDoubleClick(e)
        If e.Button = MouseButtons.Left Then 设置相机(18.0F, 20.0F, 9.0F, New Vector3(0.0F, 1.2F, 0.0F))
    End Sub

    Protected Overrides Sub OnMouseWheel(e As MouseEventArgs)
        MyBase.OnMouseWheel(e)
        If _视图 <> 声航视图模式.三维 Then Return
        Dim 比例 = If(e.Delta > 0, 0.9F, 1.1F)
        _相机.距离 = Math.Clamp(_相机.距离 * 比例, 3.0F, 18.0F)
        Invalidate()
    End Sub

    Protected Overrides Sub OnKeyDown(e As KeyEventArgs)
        MyBase.OnKeyDown(e)
        Select Case e.KeyCode
            Case Keys.D1, Keys.NumPad1 : 设置视图(声航视图模式.平面) : e.Handled = True
            Case Keys.D3, Keys.NumPad3 : 设置视图(声航视图模式.三维) : e.Handled = True
            Case Keys.T : 设置相机(0.0F, 68.0F, 9.0F, New Vector3(0.0F, 1.2F, 0.0F)) : e.Handled = True
            Case Keys.S : 设置相机(90.0F, 18.0F, 9.0F, New Vector3(0.0F, 1.2F, 0.0F)) : e.Handled = True
            Case Keys.L : 设置相机(0.0F, 5.0F, 3.2F, New Vector3(0.0F, 1.2F, 3.2F)) : e.Handled = True
            Case Keys.R : 设置相机(18.0F, 20.0F, 9.0F, New Vector3(0.0F, 1.2F, 0.0F)) : e.Handled = True
        End Select
    End Sub

    Private Sub 命中对象(位置 As Point)
        If _场景 Is Nothing Then Return
        Dim 最近 As 声航源 = Nothing
        Dim 最近距 As Single = _命中半径
        For Each 源 In _场景.源列表
            If 源.类型 = 声航源类型.声床 Then Continue For
            Dim 三维 = 对象位置(源)
            If 三维 Is Nothing Then Continue For
            Dim q = 投影(三维.Value)
            If Not q.有效 Then Continue For
            Dim d = CSng(Math.Sqrt((q.X - 位置.X) ^ 2 + (q.Y - 位置.Y) ^ 2))
            If d < 最近距 Then 最近距 = d : 最近 = 源
        Next
        If 最近 IsNot Nothing Then RaiseEvent 元素点击(最近.标识)
    End Sub

    Protected Overrides Sub Dispose(disposing As Boolean)
        If disposing Then
            标题字体.Dispose()
            正文.Dispose()
            小字.Dispose()
            微字.Dispose()
            空字体.Dispose()
            _视图菜单.Dispose()
        End If
        MyBase.Dispose(disposing)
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

        ' 标题区按实际字体高度推进，避免高 DPI 下说明和状态提示互相覆盖。
        Dim 标题X = 16.0F
        Dim 标题Y = 10.0F
        Dim 标题高 = Math.Max(18.0F, g.MeasureString("空间舞台", 标题字体).Height)
        Dim 说明Y = 标题Y + 标题高 + 2.0F
        Dim 说明高 = Math.Max(14.0F, g.MeasureString("按节目声床布局摆放；电平只读取物理 PCM 槽位", 小字).Height)
        Dim 提示Y = 说明Y + 说明高 + 1.0F
        Dim 提示高 = Math.Max(12.0F, g.MeasureString("3D · 偏航 18° 俯仰 20° · 拖拽旋转 / 滚轮缩放 / 右键切换", 微字).Height)
        Dim 左内容顶 = 提示Y + 提示高 + 8.0F
        g.DrawString("空间舞台", 标题字体, New SolidBrush(文字), 标题X, 标题Y)
        g.DrawString("按节目声床布局摆放；电平只读取物理 PCM 槽位", 小字, New SolidBrush(次要), 标题X + 1.0F, 说明Y)
        Dim 视图提示 = If(_视图 = 声航视图模式.三维,
            $"3D · 偏航 {CInt(_相机.偏航)}° 俯仰 {CInt(_相机.俯仰)}° · 拖拽旋转 / 滚轮缩放 / 右键切换",
            "平面 · 右键切换 3D")
        g.DrawString(视图提示, 微字, New SolidBrush(Color.FromArgb(130, 次要)), 标题X + 1.0F, 提示Y)
        Dim 切换文本 = If(_视图 = 声航视图模式.三维, "3D", "平面")
        Dim 切换色 = If(_视图 = 声航视图模式.三维, 青, 琥)
        Dim 切换宽 = g.MeasureString(切换文本, 小字).Width + 18
        Dim 标题宽 = g.MeasureString("空间舞台", 标题字体).Width
        _视图按钮 = New RectangleF(标题X + 标题宽 + 12, 标题Y - 1, 切换宽,
                                    Math.Max(23.0F, 标题高 + 2.0F))
        填充圆角(g, _视图按钮, 5, Color.FromArgb(24, 切换色))
        描边圆角(g, _视图按钮, 5, Color.FromArgb(110, 切换色), 1)
        Using sf As New StringFormat With {.Alignment = StringAlignment.Center, .LineAlignment = StringAlignment.Center}
            g.DrawString(切换文本, 小字, New SolidBrush(切换色), _视图按钮, sf)
        End Using

        Dim 胶囊高 = Math.Max(23.0F, g.MeasureString("头部追踪 开", 小字).Height + 8.0F)
        Dim 胶囊步 = 胶囊高 + 5.0F
        Dim 胶囊Y = Math.Max(标题Y + 2.0F, 10.0F)
        Dim 路由 = If(_场景 Is Nothing, 声航路由.锁定, _场景.路由)
        Dim 路由宽 = 绘制胶囊(g, ClientSize.Width - 20, 胶囊Y, 路由文本(路由), 路由颜色(路由), True)
        胶囊Y += 胶囊步
        Dim 追踪 = If(_场景 IsNot Nothing AndAlso _场景.头部追踪, "头部追踪 开", "头部追踪 关")
        绘制胶囊(g, ClientSize.Width - 20, 胶囊Y, 追踪, 次要, False)
        Dim 右内容底 = 胶囊Y + 胶囊高
        If 节目数 > 0 Then
            Dim 输出数 = If(_有快照, CInt(_快照.channels), 0)
            Dim 文本 = If(有逐路, $"节目 {节目数}ch · 输出 {输出数}ch", $"节目 {节目数}ch · 输出 {输出数}ch 下混")
            胶囊Y += 胶囊步
            绘制胶囊(g, ClientSize.Width - 20, 胶囊Y, 文本, If(有逐路, 青, 琥), False)
            右内容底 = 胶囊Y + 胶囊高
        End If

        _命中半径 = Math.Clamp(Math.Min(ClientSize.Width, ClientSize.Height) * 0.035F, 18.0F, 30.0F)
        Dim 视图内容顶 = Math.Max(左内容顶, 右内容底) + 8.0F
        If _视图 = 声航视图模式.三维 Then
            绘制三维视图(g, 节目数, 槽, 有逐路, 视图内容顶)
            Return
        End If

        Dim 顶 = Math.Max(视图内容顶, 72.0F)
        Dim 底 = ClientSize.Height - Math.Max(24.0F, 提示高 + 10.0F)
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
            绘制空场景提示(g, 中心.X, 中心.Y + 52)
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
        Dim 未定位 = 未定位对象数()
        Dim 右字 = If(未定位 > 0, $"未定位 {未定位} · 场景源 {源数}", $"场景源 {源数}")
        Dim 右宽 = g.MeasureString(右字, 微字).Width
        g.DrawString(右字, 微字, New SolidBrush(If(未定位 > 0, 琥, 次要)), ClientSize.Width - 20 - 右宽, ClientSize.Height - 24)
    End Sub

    Private Sub 绘制空场景提示(g As Graphics, 中心X As Single, 顶部 As Single)
        Dim 锁定 = _场景 IsNot Nothing AndAlso _场景.路由 = 声航路由.锁定
        Dim 文案 = If(锁定, "暂无可编辑的空间场景", "等待多声道 PCM 或 IAMF 场景")
        Using 刷 As New SolidBrush(次要)
            g.DrawString(文案, 空字体, 刷, 中心X - g.MeasureString(文案, 空字体).Width / 2, 顶部)
            If 锁定 Then
                Const 说明 As String = "授权模块不可用时，播放器会尝试 FFmpeg 基础解码。"
                g.DrawString(说明, 小字, 刷, 中心X - g.MeasureString(说明, 小字).Width / 2, 顶部 + 28)
            End If
        End Using
    End Sub

    Private Sub 绘制三维视图(g As Graphics, 节目数 As Integer,
                              槽 As List(Of 声航布局槽位), 有逐路 As Boolean,
                              视口顶 As Single)
        Dim 视口底距 = Math.Max(26.0F, g.MeasureString("场景源 0 · 3D", 微字).Height + 12.0F)
        _视口 = New RectangleF(20, 视口顶, Math.Max(1.0F, ClientSize.Width - 40.0F),
                               Math.Max(1.0F, ClientSize.Height - 视口顶 - 视口底距))
        If _视口.Width < 80 OrElse _视口.Height < 80 Then Return
        更新投影()
        _三维标签.Clear()
        _三维障碍.Clear()

        Dim 状态 = g.Save()
        g.SetClip(_视口)
        Try
            Using 刷 As New LinearGradientBrush(_视口, Color.FromArgb(12, 16, 24),
                                               Color.FromArgb(5, 7, 10), 90.0F)
                g.FillRectangle(刷, _视口)
            End Using
            绘制三维房间(g)
            绘制地面环(g, 0.62F, Color.FromArgb(58, 青), 1.0F)
            绘制地面环(g, 2.7F, Color.FromArgb(22, 蓝), 1.0F)

            If 槽.Count = 0 Then
                绘制空场景提示(g, _视口.Left + _视口.Width * 0.5F, _视口.Top + _视口.Height * 0.54F)
                Return
            End If

            ' 地面投影先画，形成音箱/对象的落点。
            For Each 项 In 槽
                Dim p = 三维位置(项)
                Dim 影 = 投影(New Vector3(p.X, 0.02F, p.Z))
                If 影.有效 Then
                    Dim 半径 = Math.Clamp(9.0F * (9.0F / 影.深度), 4.0F, 14.0F)
                    Using 刷 As New SolidBrush(Color.FromArgb(38, If(项.高度层, 蓝, 青)))
                        g.FillEllipse(刷, 影.X - 半径, 影.Y - 半径 * 0.35F, 半径 * 2, 半径 * 0.7F)
                    End Using
                    If 项.高度层 Then
                        Dim 顶 = 投影(p)
                        If 顶.有效 Then 三维线(g, 影.X, 影.Y, 顶.X, 顶.Y,
                            Color.FromArgb(55, 蓝), 1.0F, True)
                    Else
                        Dim 顶 = 投影(p)
                        If 顶.有效 Then 三维线(g, 影.X, 影.Y, 顶.X, 顶.Y,
                            Color.FromArgb(26, 青), 1.0F, True)
                    End If
                End If
            Next

            ' 音箱按视空间深度从远到近绘制。
            Dim 排序 = New List(Of 声航布局槽位)(槽)
            排序.Sort(Function(a, b)
                          Dim qa = 投影(三维位置(a))
                          Dim qb = 投影(三维位置(b))
                          If Not qa.有效 Then Return 1
                          If Not qb.有效 Then Return -1
                          Return qb.深度.CompareTo(qa.深度)
                      End Function)
            For Each 项 In 排序
                Dim p = 三维位置(项)
                Dim q = 投影(p)
                If Not q.有效 Then Continue For
                Dim db = -120.0F
                If 有逐路 AndAlso 项.索引 < _快照.peak.Length AndAlso 项.索引 < CInt(_快照.channels) Then
                    db = 线性分贝(_快照.peak(项.索引))
                End If
                绘制三维音箱(g, 项, q, db, 有逐路)
            Next

            ' 对象：先画听者到对象的连线，再按深度绘制发光点。
            If _场景 IsNot Nothing Then
                Dim 对象列表 As New List(Of 声航源)()
                For Each 源 In _场景.源列表
                    If 源.类型 = 声航源类型.声床 Then Continue For
                    If 对象位置(源) IsNot Nothing Then 对象列表.Add(源)
                Next
                对象列表.Sort(Function(a, b)
                                  Dim qa = 投影(对象位置(a).Value)
                                  Dim qb = 投影(对象位置(b).Value)
                                  If Not qa.有效 Then Return 1
                                  If Not qb.有效 Then Return -1
                                  Return qb.深度.CompareTo(qa.深度)
                              End Function)
                Dim 听者 = 投影(New Vector3(0.0F, 听者高度, 0.0F))
                For Each 源 In 对象列表
                    Dim q = 投影(对象位置(源).Value)
                    If Not q.有效 Then Continue For
                    If 听者.有效 Then
                        三维线(g, 听者.X, 听者.Y, q.X, q.Y,
                            Color.FromArgb(If(源 Is _当前元素, 105, 45), 对象颜色(源)), 1.0F, False)
                    End If
                    绘制三维对象(g, 源, q, 源 Is _当前元素)
                Next
            End If

            ' 听者放在对象之后，避免被前排对象盖住。
            Dim 听者点 = 投影(New Vector3(0.0F, 听者高度, 0.0F))
            If 听者点.有效 Then 绘制三维听者(g, 听者点)

            ' 房间左右方向标记与高度层说明。
            Dim 左 = 投影(New Vector3(-房间半宽 - 0.16F, 0.02F, 0.0F))
            Dim 右 = 投影(New Vector3(房间半宽 + 0.16F, 0.02F, 0.0F))
            Dim 方向色 As New SolidBrush(Color.FromArgb(105, 125, 145))
            Try
                If 左.有效 Then 绘制方向字(g, "左", 左, 方向色)
                If 右.有效 Then 绘制方向字(g, "右", 右, 方向色)
            Finally
                方向色.Dispose()
            End Try
            If 槽.Any(Function(项) 项.高度层) Then
                Dim 徽 = New RectangleF(_视口.Left + 10, _视口.Top + 8, 74, 18)
                填充圆角(g, 徽, 5, Color.FromArgb(34, 蓝))
                描边圆角(g, 徽, 5, Color.FromArgb(100, 蓝), 1)
                g.DrawString("HEIGHT 层", 微字, New SolidBrush(蓝), 徽.X + 7, 徽.Y + 2)
            End If
            绘制三维标签(g)
        Finally
            g.Restore(状态)
        End Try

        ' 底部图例与操作提示。
        g.DrawString(If(有逐路, "● 实时物理峰值", "○ 节目布局 · 逐路电平不可用"), 微字,
            New SolidBrush(If(有逐路, 青, 次要)), 20, ClientSize.Height - 24)
        Dim 源数 = If(_场景 Is Nothing, 0, _场景.源列表.Count)
        Dim 未定位 = 未定位对象数()
        Dim 右字 = If(未定位 > 0, $"未定位 {未定位} · 场景源 {源数} · 3D", $"场景源 {源数} · 3D")
        Dim 右宽 = g.MeasureString(右字, 微字).Width
        g.DrawString(右字, 微字, New SolidBrush(If(未定位 > 0, 琥, 次要)), ClientSize.Width - 20 - 右宽, ClientSize.Height - 24)
    End Sub

    Private Sub 更新投影()
        If _视口.Width < 1 OrElse _视口.Height < 1 Then Return
        Dim 偏航 = _相机.偏航 * Math.PI / 180.0
        Dim 俯仰 = _相机.俯仰 * Math.PI / 180.0
        Dim cp = CSng(Math.Cos(俯仰))
        Dim 眼 = New Vector3(
            _相机.目标.X + CSng(Math.Sin(偏航)) * cp * _相机.距离,
            _相机.目标.Y + CSng(Math.Sin(俯仰)) * _相机.距离,
            _相机.目标.Z - CSng(Math.Cos(偏航)) * cp * _相机.距离)
        Dim 视图 = Matrix4x4.CreateLookAt(眼, _相机.目标, Vector3.UnitY)
        Dim 透视 = Matrix4x4.CreatePerspectiveFieldOfView(
            CSng(46.0 * Math.PI / 180.0), _视口.Width / _视口.Height, 0.1F, 100.0F)
        _视图投影 = 视图 * 透视
    End Sub

    Private Function 投影(p As Vector3) As 声航投影点
        Dim 裁剪 = Vector4.Transform(New Vector4(p, 1.0F), _视图投影)
        If 裁剪.W <= 0.12F Then Return New 声航投影点 With {.有效 = False}
        Dim ndcX = -裁剪.X / 裁剪.W
        Dim ndcY = 裁剪.Y / 裁剪.W
        If ndcX < -1.5F OrElse ndcX > 1.5F OrElse ndcY < -1.5F OrElse ndcY > 1.5F Then
            Return New 声航投影点 With {.有效 = False}
        End If
        Return New 声航投影点 With {
            .有效 = True,
            .X = _视口.Left + (ndcX + 1.0F) * 0.5F * _视口.Width,
            .Y = _视口.Top + (1.0F - ndcY) * 0.5F * _视口.Height,
            .深度 = 裁剪.W}
    End Function

    Private Function 三维位置(项 As 声航布局槽位) As Vector3
        If 项.低音 Then Return New Vector3(0.0F, 0.28F, 2.80F)
        Dim 弧度 = 项.角度 * Math.PI / 180.0
        If 项.高度层 Then
            ' native 的高度扬声器在单位球上是 45° 仰角；按实际吊顶高度
            ' 反算水平距离，而不是把顶环画到房间边缘。这样 7.1.4/5.1.4
            ' 的顶环与 DSP 的 ±45° 方向一致。
            Dim 顶高 = 房间顶 - 0.24F - 听者高度
            Dim 仰角 = If(项.仰角 > 0.01F, 项.仰角, 45.0F)
            Dim 顶水平 As Single = CSng(顶高 / Math.Tan(仰角 * Math.PI / 180.0))
            Return New Vector3(CSng(Math.Sin(弧度)) * 顶水平, 房间顶 - 0.24F,
                               CSng(Math.Cos(弧度)) * 顶水平)
        End If
        Dim 水平 = 3.55F * 项.半径比例
        Return New Vector3(CSng(Math.Sin(弧度)) * 水平, 听者高度,
                           CSng(Math.Cos(弧度)) * 水平)
    End Function

    Private Function 未定位对象数() As Integer
        If _场景 Is Nothing Then Return 0
        Dim 数 = 0
        For Each 源 In _场景.源列表
            If 源.类型 = 声航源类型.声床 Then Continue For
            If 对象位置(源) Is Nothing Then 数 += 1
        Next
        Return 数
    End Function

    Private Function 对象位置(源 As 声航源) As Vector3?
        If 源.极坐标 Then
            Dim 方位 = 源.方位角 * Math.PI / 180.0
            Dim 仰角 = Math.Clamp(源.仰角, -89.0F, 89.0F) * Math.PI / 180.0
            Dim 距离 = 2.65F
            Dim 水平 = CSng(Math.Cos(仰角)) * 距离
            Return New Vector3(CSng(Math.Sin(方位)) * 水平,
                               听者高度 + CSng(Math.Sin(仰角)) * 距离,
                               CSng(Math.Cos(方位)) * 水平)
        End If
        If Math.Abs(源.位置X) + Math.Abs(源.位置Y) + Math.Abs(源.位置Z) <= 0.0001F Then Return Nothing
        Return New Vector3(源.位置X * 2.65F, 听者高度 + 源.位置Y * 1.85F, 源.位置Z * 2.65F)
    End Function

    Private Sub 绘制三维房间(g As Graphics)
        绘制三维面(g, New Vector3() {
            New Vector3(-房间半宽, 0.0F, -房间前后),
            New Vector3(房间半宽, 0.0F, -房间前后),
            New Vector3(房间半宽, 0.0F, 房间前后),
            New Vector3(-房间半宽, 0.0F, 房间前后)}, Color.FromArgb(20, 10, 20, 30))
        绘制三维面(g, New Vector3() {
            New Vector3(-房间半宽, 0.0F, -房间前后),
            New Vector3(房间半宽, 0.0F, -房间前后),
            New Vector3(房间半宽, 房间顶, -房间前后),
            New Vector3(-房间半宽, 房间顶, -房间前后)}, Color.FromArgb(24, 14, 24, 34))
        绘制三维面(g, New Vector3() {
            New Vector3(-房间半宽, 0.0F, -房间前后),
            New Vector3(-房间半宽, 0.0F, 房间前后),
            New Vector3(-房间半宽, 房间顶, 房间前后),
            New Vector3(-房间半宽, 房间顶, -房间前后)}, Color.FromArgb(13, 20, 42, 56))
        绘制三维面(g, New Vector3() {
            New Vector3(房间半宽, 0.0F, -房间前后),
            New Vector3(房间半宽, 0.0F, 房间前后),
            New Vector3(房间半宽, 房间顶, 房间前后),
            New Vector3(房间半宽, 房间顶, -房间前后)}, Color.FromArgb(13, 20, 42, 56))
        绘制三维面(g, New Vector3() {
            New Vector3(-房间半宽, 房间顶, -房间前后),
            New Vector3(房间半宽, 房间顶, -房间前后),
            New Vector3(房间半宽, 房间顶, 房间前后),
            New Vector3(-房间半宽, 房间顶, 房间前后)}, Color.FromArgb(12, 89, 168, 255))

        Dim 地 As New Pen(Color.FromArgb(28, 63, 92), 1.0F)
        Dim 墙 As New Pen(Color.FromArgb(22, 63, 92), 1.0F)
        Dim 顶 As New Pen(Color.FromArgb(34, 53, 120, 160), 1.0F)
        Try
            For i As Single = -房间前后 To 房间前后 Step 1.0F
                三维线(g, New Vector3(-房间半宽, 0.0F, i), New Vector3(房间半宽, 0.0F, i), 地.Color, 1.0F, False)
                三维线(g, New Vector3(i, 0.0F, -房间前后), New Vector3(i, 0.0F, 房间前后), 地.Color, 1.0F, False)
            Next
            ' 后墙与左右墙的竖向龙骨。
            For i As Single = -房间半宽 To 房间半宽 Step 1.0F
                三维线(g, New Vector3(i, 0.0F, -房间前后), New Vector3(i, 房间顶, -房间前后), 墙.Color, 1.0F, False)
            Next
            For i As Single = -房间前后 To 房间前后 Step 1.0F
                三维线(g, New Vector3(-房间半宽, 0.0F, i), New Vector3(-房间半宽, 房间顶, i), 墙.Color, 1.0F, False)
                三维线(g, New Vector3(房间半宽, 0.0F, i), New Vector3(房间半宽, 房间顶, i), 墙.Color, 1.0F, False)
            Next
            ' 高度层顶面网格。
            For i As Single = -房间半宽 To 房间半宽 Step 1.0F
                三维线(g, New Vector3(i, 房间顶, -房间前后), New Vector3(i, 房间顶, 房间前后), 顶.Color, 1.0F, False)
            Next
            For i As Single = -房间前后 To 房间前后 Step 1.0F
                三维线(g, New Vector3(-房间半宽, 房间顶, i), New Vector3(房间半宽, 房间顶, i), 顶.Color, 1.0F, False)
            Next
            ' 前墙只留一条基准线，避免遮挡前排音箱。
            三维线(g, New Vector3(-房间半宽, 0.0F, 房间前后), New Vector3(房间半宽, 0.0F, 房间前后),
                Color.FromArgb(90, 青), 1.5F, False)
        Finally
            地.Dispose()
            墙.Dispose()
            顶.Dispose()
        End Try
    End Sub

    Private Sub 绘制地面环(g As Graphics, 半径 As Single, 色 As Color, 宽 As Single)
        Const 段数 As Integer = 46
        Dim 点(段数 - 1) As PointF
        For i = 0 To 段数 - 1
            Dim 角 = Math.PI * 2.0 * i / 段数
            Dim q = 投影(New Vector3(CSng(Math.Sin(角)) * 半径, 0.02F,
                                      CSng(Math.Cos(角)) * 半径))
            If Not q.有效 Then Return
            点(i) = New PointF(q.X, q.Y)
        Next
        Using 笔 As New Pen(色, 宽)
            g.DrawPolygon(笔, 点)
        End Using
    End Sub

    Private Sub 绘制方向字(g As Graphics, 文本 As String, q As 声航投影点, 刷 As Brush)
        Dim x = Math.Clamp(q.X - 4.0F, _视口.Left + 3.0F, _视口.Right - 20.0F)
        Dim y = Math.Clamp(q.Y + 2.0F, _视口.Top + 3.0F, _视口.Bottom - 18.0F)
        g.DrawString(文本, 微字, 刷, x, y)
    End Sub

    Private Sub 绘制三维面(g As Graphics, 点 As Vector3(), 色 As Color)
        If 点.Length <> 4 Then Return
        Dim qs(3) As PointF
        For i = 0 To 3
            Dim q = 投影(点(i))
            If Not q.有效 Then Return
            qs(i) = New PointF(q.X, q.Y)
        Next
        Using 刷 As New SolidBrush(色)
            g.FillPolygon(刷, qs)
        End Using
    End Sub

    Private Sub 绘制三维音箱(g As Graphics, 项 As 声航布局槽位, q As 声航投影点,
                               db As Single, 有逐路 As Boolean)
        Dim 色 = If(项.高度层, 蓝, If(项.低音, 琥, 青))
        Dim 比例 = Math.Clamp(9.0F / q.深度, 0.55F, 1.35F)
        Dim 宽 = 19.0F * 比例
        Dim 高 = 28.0F * 比例
        Dim 矩形 = New RectangleF(q.X - 宽 / 2, q.Y - 高 / 2, 宽, 高)
        填充圆角(g, 矩形, 4.0F * 比例, Color.FromArgb(42, 色))
        描边圆角(g, 矩形, 4.0F * 比例, Color.FromArgb(165, 色), 1.0F)
        Using 刷 As New SolidBrush(Color.FromArgb(时亮(有逐路, db), 色))
            Dim 鼓 = 宽 * 0.46F
            g.FillEllipse(刷, q.X - 鼓 / 2, 矩形.Y + 高 * 0.18F, 鼓, 鼓)
            g.FillEllipse(刷, q.X - 鼓 / 2, 矩形.Y + 高 * 0.52F, 鼓, 鼓)
        End Using
        _三维标签.Add(New 三维标签项 With {
            .文本 = 项.名称,
            .子文本 = If(有逐路, $"{分贝文本(db)} dB", ""),
            .锚 = New PointF(q.X, q.Y),
            .色 = 色,
            .强调 = False,
            .优先 = If(项.低音, 3, If(项.高度层, 2, 1))})
    End Sub

    Private Sub 绘制三维对象(g As Graphics, 源 As 声航源, q As 声航投影点, 选中 As Boolean)
        Dim 色 = 对象颜色(源)
        Dim 半径 = Math.Clamp(7.0F * (9.0F / q.深度), 4.0F, 11.0F)
        Dim 扩散 = Math.Clamp(源.扩散 * 40.0F, 0.0F, 30.0F)
        If 扩散 > 1.0F Then
            Using 刷 As New SolidBrush(Color.FromArgb(28, 色))
                g.FillEllipse(刷, q.X - 半径 - 扩散, q.Y - 半径 - 扩散,
                    半径 * 2 + 扩散 * 2, 半径 * 2 + 扩散 * 2)
            End Using
        End If
        Using 刷 As New SolidBrush(Color.FromArgb(If(选中, 190, 80), 色))
            g.FillEllipse(刷, q.X - 半径 * 2.2F, q.Y - 半径 * 2.2F, 半径 * 4.4F, 半径 * 4.4F)
        End Using
        Using 刷 As New SolidBrush(色)
            g.FillEllipse(刷, q.X - 半径, q.Y - 半径, 半径 * 2, 半径 * 2)
        End Using
        If 选中 Then
            Using 笔 As New Pen(Color.FromArgb(210, 文字), 1.5F)
                g.DrawEllipse(笔, q.X - 半径 - 5, q.Y - 半径 - 5, 半径 * 2 + 10, 半径 * 2 + 10)
            End Using
        End If

        Dim db = 对象分贝(源)
        _三维障碍.Add(New RectangleF(q.X - 半径 - 扩散 - 3, q.Y - 半径 - 扩散 - 3,
                                      (半径 + 扩散 + 3) * 2, (半径 + 扩散 + 3) * 2))
        _三维标签.Add(New 三维标签项 With {
            .文本 = 源.简短名称,
            .子文本 = If(db > -120.0F, $"{分贝文本(db)} dB", ""),
            .锚 = New PointF(q.X, q.Y),
            .色 = 色,
            .强调 = 选中,
            .优先 = If(选中, 5, 4)})
    End Sub

    Private Sub 绘制三维标签(g As Graphics)
        Dim 已占 As New List(Of RectangleF)(_三维障碍)
        _三维标签.Sort(Function(a, b) b.优先.CompareTo(a.优先))
        For Each 项 In _三维标签
            Dim 文本 = 项.文本
            If 项.子文本.Length > 0 Then 文本 &= "  " & 项.子文本
            Dim 宽 = g.MeasureString(文本, 微字).Width + 11.0F
            Dim 高 = 18.0F
            Dim 候选 As New List(Of PointF) From {
                New PointF(项.锚.X + 11, 项.锚.Y - 高 / 2),
                New PointF(项.锚.X - 宽 - 11, 项.锚.Y - 高 / 2),
                New PointF(项.锚.X - 宽 / 2, 项.锚.Y - 高 - 10),
                New PointF(项.锚.X - 宽 / 2, 项.锚.Y + 10),
                New PointF(项.锚.X + 9, 项.锚.Y - 高 - 9),
                New PointF(项.锚.X + 9, 项.锚.Y + 9),
                New PointF(项.锚.X - 宽 - 9, 项.锚.Y - 高 - 9),
                New PointF(项.锚.X - 宽 - 9, 项.锚.Y + 9)}
            For Each 偏移 In New Single() {26.0F, 40.0F}
                候选.Add(New PointF(项.锚.X + 偏移, 项.锚.Y - 高 / 2))
                候选.Add(New PointF(项.锚.X - 宽 - 偏移, 项.锚.Y - 高 / 2))
                候选.Add(New PointF(项.锚.X - 宽 / 2, 项.锚.Y - 高 - 偏移))
                候选.Add(New PointF(项.锚.X - 宽 / 2, 项.锚.Y + 偏移))
                候选.Add(New PointF(项.锚.X + 偏移, 项.锚.Y - 高 - 偏移))
                候选.Add(New PointF(项.锚.X + 偏移, 项.锚.Y + 偏移))
                候选.Add(New PointF(项.锚.X - 宽 - 偏移, 项.锚.Y - 高 - 偏移))
                候选.Add(New PointF(项.锚.X - 宽 - 偏移, 项.锚.Y + 偏移))
            Next
            Dim 选定 As RectangleF = RectangleF.Empty
            Dim 找到 As Boolean = False
            For Each 点 In 候选
                Dim r = New RectangleF(点.X, 点.Y, 宽, 高)
                If r.Left < _视口.Left + 3 OrElse r.Right > _视口.Right - 3 OrElse
                   r.Top < _视口.Top + 3 OrElse r.Bottom > _视口.Bottom - 3 Then Continue For
                Dim 碰撞 = False
                For Each 旧 In 已占
                    Dim 扩展 = New RectangleF(旧.X - 3, 旧.Y - 3, 旧.Width + 6, 旧.Height + 6)
                    If r.IntersectsWith(扩展) Then 碰撞 = True : Exit For
                Next
                If Not 碰撞 Then 选定 = r : 找到 = True : Exit For
            Next
            If Not 找到 Then Continue For
            项.放置 = 选定
            已占.Add(选定)
            Dim 接X = If(项.锚.X < 选定.Left, 选定.Left, If(项.锚.X > 选定.Right, 选定.Right, 项.锚.X))
            Dim 接Y = If(项.锚.Y < 选定.Top, 选定.Top, If(项.锚.Y > 选定.Bottom, 选定.Bottom, 项.锚.Y))
            三维线(g, 项.锚.X, 项.锚.Y, 接X, 接Y, Color.FromArgb(70, 项.色), 1.0F, False)
            填充圆角(g, 选定, 5, Color.FromArgb(218, 卡背景二))
            描边圆角(g, 选定, 5, Color.FromArgb(If(项.强调, 170, 85), 项.色), 1)
            g.DrawString(文本, 微字, New SolidBrush(文字),
                New RectangleF(选定.X + 5, 选定.Y + 2, 选定.Width - 10, 14))
        Next
    End Sub

    Private Sub 绘制三维听者(g As Graphics, q As 声航投影点)
        _三维障碍.Add(New RectangleF(q.X - 16, q.Y - 16, 54, 32))
        Using 刷 As New SolidBrush(Color.FromArgb(190, 青))
            g.FillEllipse(刷, q.X - 5, q.Y - 6, 10, 10)
        End Using
        Using 笔 As New Pen(Color.FromArgb(120, 青), 1.0F)
            g.DrawEllipse(笔, q.X - 14, q.Y - 14, 28, 28)
        End Using
        _三维标签.Add(New 三维标签项 With {
            .文本 = "听者", .子文本 = "", .锚 = New PointF(q.X, q.Y),
            .色 = 青, .强调 = True, .优先 = 7})
    End Sub

    Private Sub 三维线(g As Graphics, x1 As Single, y1 As Single, x2 As Single, y2 As Single,
                        色 As Color, 宽 As Single, 虚线 As Boolean)
        Using 笔 As New Pen(色, 宽)
            If 虚线 Then 笔.DashStyle = DashStyle.Dash
            g.DrawLine(笔, x1, y1, x2, y2)
        End Using
    End Sub

    Private Sub 三维线(g As Graphics, a As Vector3, b As Vector3, 色 As Color, 宽 As Single, 虚线 As Boolean)
        Dim qa = 投影(a)
        Dim qb = 投影(b)
        If qa.有效 AndAlso qb.有效 Then 三维线(g, qa.X, qa.Y, qb.X, qb.Y, 色, 宽, 虚线)
    End Sub

    Private Function 对象颜色(源 As 声航源) As Color
        If 源 Is _当前元素 Then Return 文字
        Return If(源.类型 = 声航源类型.HOA, 琥, 红)
    End Function

    Private Function 对象分贝(源 As 声航源) As Single
        If _电平列表 Is Nothing Then Return -120.0F
        For Each 项 In _电平列表
            If 项.标识 = 源.标识 Then Return 线性分贝(项.峰值)
        Next
        Return -120.0F
    End Function

    Private Shared Function 时亮(有逐路 As Boolean, db As Single) As Integer
        If Not 有逐路 Then Return 150
        Return Math.Clamp(CInt((db + 60.0F) / 60.0F * 210.0F), 55, 230)
    End Function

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
        Dim 高 = Math.Max(23.0F, 大小.Height + 8.0F)
        Dim 矩形 = New RectangleF(右边缘 - 宽, y, 宽, 高)
        填充圆角(g, 矩形, 5, Color.FromArgb(24, 色))
        描边圆角(g, 矩形, 5, Color.FromArgb(110, 色), 1)
        Using sf As New StringFormat With {.Alignment = StringAlignment.Center, .LineAlignment = StringAlignment.Center}
            g.DrawString(文本, 小字, New SolidBrush(If(强调, 色, 文字)), 矩形, sf)
        End Using
        Return 宽
    End Function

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
        BackColor = Color.FromArgb(24, 24, 24)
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

        Dim 标题Y = 10.0F
        Dim 标题高 = Math.Max(18.0F, g.MeasureString("物理输出", 标题字体).Height)
        Dim 内容顶 = 标题Y + 标题高 + 8.0F
        g.DrawString("物理输出", 标题字体, New SolidBrush(文字), 18, 标题Y)
        Dim 格式 = If(Not _有快照, "等待 PCM",
            If(_快照.route = 2UI, "编码直通 · 监听不可用",
            $"PCM {输出数}ch · {_快照.sampleRate / 1000.0:0.#} kHz"))
        Dim 格式宽 = g.MeasureString(格式, 正文字体).Width
        g.DrawString(格式, 正文字体, New SolidBrush(If(_有快照 AndAlso _快照.route = 1UI, 青, 次要)),
            ClientSize.Width - 18 - 格式宽, 标题Y + 3.0F)

        Dim 左宽 = Math.Max(420.0F, ClientSize.Width * 0.64F)
        Dim 表区 = New RectangleF(18, 内容顶, 左宽 - 28,
                                  Math.Max(1.0F, ClientSize.Height - 内容顶 - 12.0F))
        If 槽.Count > 0 Then
            绘制电平表(g, 槽, 表区, 节目数, 输出数, 有逐路)
        Else
            g.DrawString("等待节目声床或物理输出。", 正文字体, New SolidBrush(次要), 18, 内容顶 + 8.0F)
        End If

        Dim 右X = 左宽 + 8
        Dim 右宽 = ClientSize.Width - 右X - 18
        If 右宽 > 180 Then
            Dim 响度高 = Math.Max(62.0F, g.MeasureString("节目响度", 小字).Height +
                g.MeasureString("M —   S —   I — LUFS", 数值字体).Height +
                g.MeasureString("LRA —   TP —", 微字).Height + 18.0F)
            Dim 响度卡 = New RectangleF(右X, 内容顶 - 1.0F, 右宽, 响度高)
            填充圆角(g, 响度卡, 8, 卡背景二)
            g.DrawString("节目响度", 小字, New SolidBrush(次要), 响度卡.X + 10, 响度卡.Y + 6)
            Dim 有响度 = _有快照 AndAlso _快照.programmeChannels > 0UI
            Dim 值 = If(有响度, $"M {读数(_快照.momentary)}   S {读数(_快照.shortTerm)}   I {读数(_快照.integrated)} LUFS", "M —   S —   I — LUFS")
            g.DrawString(值, 数值字体, New SolidBrush(If(有响度, 青, 次要)), 响度卡.X + 10, 响度卡.Y + 24)
            Dim 副 = If(有响度, $"LRA {读数(_快照.rangeLu)} LU   TP {读数(_快照.maxTruePeak)} dBTP", "LRA —   TP —")
            g.DrawString(副, 微字, New SolidBrush(次要), 响度卡.X + 10, 响度卡.Y + 44)

            Dim 流顶 = 响度卡.Bottom + 8.0F
            Dim 流卡 = New RectangleF(右X, 流顶, 右宽,
                                      Math.Max(1.0F, ClientSize.Height - 流顶 - 12.0F))
            填充圆角(g, 流卡, 8, 卡背景二)
            If 流卡.Height >= Math.Max(22.0F, g.MeasureString("Ag", 小字).Height + 8.0F) + 44.0F Then
                g.DrawString("信号流", 小字, New SolidBrush(次要), 流卡.X + 10, 流卡.Y + 6)
            End If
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
        Dim 芯高 = Math.Max(22.0F, g.MeasureString("Ag", 小字).Height + 8.0F)
        Dim 状态 = g.Save()
        g.SetClip(Rectangle.Ceiling(卡))
        Try
            Dim 紧凑 = 卡.Height < 芯高 + 44.0F
            Dim y = If(紧凑, 卡.Y + 2.0F,
                       卡.Y + Math.Max(22.0F, g.MeasureString("信号流", 小字).Height + 10.0F))
            Dim x = 卡.X + 10
            Dim 节目 = $"{若(节目数)}ch"
            Dim 监听 = If(节目数 = 输出数, "直通", "下混")
            Dim 输出 = $"{若(输出数)}ch"
            x = 绘制流芯片(g, x, y, 节目, 次要)
            x = 绘制箭头(g, x, y, 卡.Right - 10)
            x = 绘制流芯片(g, x, y, 监听, If(节目数 = 输出数, 青, 琥))
            x = 绘制箭头(g, x, y, 卡.Right - 10)
            x = 绘制流芯片(g, x, y, 输出, 青)
            If 紧凑 Then Return
            Dim 副1 = If(_有快照 AndAlso 节目数 > 0 AndAlso 输出数 > 0,
                $"{_快照.programmeRate / 1000.0:0.#} kHz → {_快照.sampleRate / 1000.0:0.#} kHz · 线性 PCM", "等待输出")
            g.DrawString(副1, 微字, New SolidBrush(次要), 卡.X + 10, y + 芯高 + 5.0F)
            Dim 副2 = 接线建议(输出数)
            If 卡.Height >= 芯高 + 62.0F Then
                g.DrawString(副2, 微字, New SolidBrush(If(输出数 > 8, 琥, 次要)),
                             卡.X + 10, y + 芯高 + Math.Max(20.0F, g.MeasureString(副1, 微字).Height + 8.0F))
            End If
        Finally
            g.Restore(状态)
        End Try
    End Sub

    Private Function 绘制流芯片(g As Graphics, x As Single, y As Single, 文本 As String, 色 As Color) As Single
        Dim 宽 = g.MeasureString(文本, 小字).Width + 14
        Dim 高 = Math.Max(22.0F, g.MeasureString(文本, 小字).Height + 8.0F)
        Dim 矩形 = New RectangleF(x, y, 宽, 高)
        填充圆角(g, 矩形, 5, Color.FromArgb(22, 色))
        描边圆角(g, 矩形, 5, Color.FromArgb(90, 色), 1)
        Using sf As New StringFormat With {.Alignment = StringAlignment.Center, .LineAlignment = StringAlignment.Center}
            g.DrawString(文本, 小字, New SolidBrush(色), 矩形, sf)
        End Using
        Return 矩形.Right
    End Function

    Private Function 绘制箭头(g As Graphics, x As Single, y As Single, 最大 As Single) As Single
        Dim 高 = Math.Max(22.0F, g.MeasureString("Ag", 小字).Height + 8.0F)
        If x + 24 > 最大 Then Return x
        Using 笔 As New Pen(次要, 1)
            Dim 中线 = y + 高 / 2.0F
            g.DrawLine(笔, x + 4, 中线, x + 18, 中线)
            g.DrawLine(笔, x + 14, 中线 - 4, x + 18, 中线)
            g.DrawLine(笔, x + 14, 中线 + 4, x + 18, 中线)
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
        BackColor = Color.FromArgb(24, 24, 24)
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
        Dim 标题Y = 10.0F
        Dim 标题高 = Math.Max(18.0F, g.MeasureString("输出链路", 标题字体).Height)
        Dim y = 标题Y
        g.DrawString("输出链路", 标题字体, New SolidBrush(文字), x, y)
        y += 标题高 + 8.0F

        ' 右栏在最小窗体下会被分给 IAMF 抽屉；保留一个始终可见的安全摘要，
        ' 避免把安全状态排到裁切区域之后。窗口变高后恢复完整链路内容。
        If ClientSize.Height < 180.0F * DeviceDpi / 96.0F Then
            Dim 摘要运行 = If(Not _有快照, "—", If(_快照.running <> 0UI, "运行中", "等待输出"))
            Dim 摘要削波 = If(_有快照, _快照.clips.ToString(), "—")
            Dim 摘要行高 = Math.Max(16.0F, g.MeasureString("安全状态", 小字).Height + 4.0F)
            Dim 摘要值高 = g.MeasureString($"{摘要运行} · 削波 {摘要削波}", 微字).Height
            Dim 摘要Y = Math.Max(y, ClientSize.Height - 摘要行高 - 摘要值高 - 12.0F)
            Dim 摘要明细行高 = g.MeasureString("节目 Ag", 微字).Height + 2.0F
            Dim 节目摘要 = If(_有快照 AndAlso _快照.programmeChannels > 0UI,
                $"{_快照.programmeChannels}ch · {_快照.programmeRate / 1000.0:0.#} kHz", "—")
            Dim 监听摘要 = If(_有快照 AndAlso _快照.channels > 0UI,
                $"{_快照.channels}ch · {_快照.sampleRate / 1000.0:0.#} kHz", "—")
            Dim 输出摘要 = If(_有快照 AndAlso _快照.channels > 0UI,
                $"PCM · {If(_快照.route = 1UI, "监听处理", "直通")}", "—")
            For Each 摘要行 In New String() {$"节目  {节目摘要}", $"监听  {监听摘要}", $"输出  {输出摘要}"}
                If y + 摘要明细行高 > 摘要Y - 4.0F Then Exit For
                g.DrawString(摘要行, 微字, New SolidBrush(次要), x, y)
                y += 摘要明细行高
            Next
            g.DrawString("安全状态", 小字, New SolidBrush(次要), x, 摘要Y)
            g.DrawString($"{摘要运行} · 削波 {摘要削波}", 微字, New SolidBrush(If(_有快照 AndAlso _快照.clips > 0UI, 红, 文字)), x, 摘要Y + 摘要行高)
            Return
        End If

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
        y += Math.Max(22.0F, g.MeasureString("监听处理", 小字).Height + 8.0F)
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
        y += Math.Max(22.0F, g.MeasureString("安全状态", 小字).Height + 8.0F)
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
            y += Math.Max(22.0F, g.MeasureString("接线提示", 小字).Height + 8.0F)
            Dim 提示 = 声航电平卡.接线建议(If(_有快照, CInt(_快照.channels), 0))
            y = 绘制自动换行(g, 提示, 正文字体, If(CInt(_快照.channels) > 8, 琥, 文字), x, y, ClientSize.Width - 36, 18)
        End If

        If 剩余 > 130 AndAlso 路由 = 声航路由.内核原生 AndAlso
            (_场景 Is Nothing OrElse Not _场景.可编辑IAMF增益) Then
            y = 绘制分隔(g, x, y + 8, ClientSize.Width - 18)
            g.DrawString("专业接入", 小字, New SolidBrush(次要), x, y)
            y += Math.Max(22.0F, g.MeasureString("专业接入", 小字).Height + 8.0F)
            y = 绘制自动换行(g, "DAW / NLE：导出多声道 WAV 或 ADM，3FP 只做最终听检。", 正文字体, 文字, x, y, ClientSize.Width - 36, 17)
            y = 绘制自动换行(g, "实时：ASIO + VoiceMeeter / Dante；测量：REW 独立链路。", 正文字体, 文字, x, y, ClientSize.Width - 36, 17)
        End If
    End Sub

    Private Function 绘制行(g As Graphics, x As Single, y As Single, 名称 As String, 值 As String, Optional 色 As Color = Nothing) As Single
        If 色 = Color.Empty Then 色 = 文字
        g.DrawString(名称, 小字, New SolidBrush(次要), x, y + 2)
        Dim 值宽 = g.MeasureString(值, 正文字体).Width
        g.DrawString(值, 正文字体, New SolidBrush(色), ClientSize.Width - 18 - 值宽, y)
        Return y + Math.Max(24.0F, Math.Max(g.MeasureString(名称, 小字).Height,
                                           g.MeasureString(值, 正文字体).Height) + 8.0F)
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
        Return 当前Y + Math.Max(26.0F, g.MeasureString("Ag", 微字).Height + 12.0F)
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
