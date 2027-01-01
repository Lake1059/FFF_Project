Imports System.Drawing.Drawing2D
Imports System.Drawing.Imaging
Imports System.Globalization
Imports System.IO
Imports System.Text.RegularExpressions

''' <summary>挂接并处理标题栏中的画面尺寸与截图菜单。</summary>
Friend NotInheritable Class 播放器画面菜单控制器
    Implements IDisposable

    Private Shared ReadOnly 百分比尺寸格式 As New Regex(
        "^原始(?:宽度|高度)\s+(?<percent>\d+(?:\.\d+)?)%$",
        RegexOptions.CultureInvariant Or RegexOptions.Compiled)
    Private Shared ReadOnly 固定宽度格式 As New Regex(
        "^宽度\s+(?<width>\d+)\s+比例\s+(?<x>\d+)\s*:\s*(?<y>\d+)$",
        RegexOptions.CultureInvariant Or RegexOptions.Compiled)
    Private Shared ReadOnly 原比例尺寸格式 As New Regex(
        "^(?<axis>宽度|高度)\s+(?<value>\d+)\s+原比例$",
        RegexOptions.CultureInvariant Or RegexOptions.Compiled)

    Private ReadOnly 宿主窗口 As Form
    Private ReadOnly 画面控件 As 播放器画面控件
    Private ReadOnly 标题栏菜单 As LakeUI.ModernContextMenu
    Private ReadOnly 尺寸菜单 As LakeUI.ModernContextMenu
    Private ReadOnly 截图菜单 As LakeUI.ModernContextMenu
    Private ReadOnly 速度菜单 As LakeUI.ModernContextMenu
    Private ReadOnly 监听菜单 As LakeUI.ModernContextMenu
    Private ReadOnly 监听摘要 As New LakeUI.ModernContextMenu.ModernMenuItem("等待播放会话") With {.IsDescription = True}
    Friend Enum 监听操作
        衰减
        切断
        恢复节目
        停止测试
        重置测量
    End Enum
    Friend Event 请求监听操作(操作 As 监听操作)
    Private ReadOnly 窗口布局控制器 As 播放器窗口布局控制器
    Private ReadOnly 快照提供器 As Func(Of 播放器快照)
    Private ReadOnly 初始画面尺寸提供器 As Func(Of Size)
    Private ReadOnly 当前媒体路径提供器 As Func(Of String)
    Private ReadOnly 操作提示 As Action(Of String)
    ' 截图的帧来源。优先用内核的离屏回读（不受遮挡/最小化影响、能带 HDR 精度）；
    ' 返回 Nothing 时（旧内核）回落到屏幕抓取。
    Private ReadOnly 原始帧提供器 As Func(Of Bitmap)
    Private ReadOnly 当前旋转提供器 As Func(Of UInteger)
    Private ReadOnly 媒体信息提供器 As Func(Of 媒体信息)
    Private ReadOnly 打开声航 As Action
    Private 已释放 As Boolean

    Friend Sub New(宿主窗口值 As Form,
                   画面控件值 As 播放器画面控件,
                   标题栏菜单值 As LakeUI.ModernContextMenu,
                   尺寸菜单值 As LakeUI.ModernContextMenu,
                   截图菜单值 As LakeUI.ModernContextMenu,
                   窗口布局控制器值 As 播放器窗口布局控制器,
                   快照提供器值 As Func(Of 播放器快照),
                   初始画面尺寸提供器值 As Func(Of Size),
                   当前媒体路径提供器值 As Func(Of String),
                   操作提示值 As Action(Of String),
                   原始帧提供器值 As Func(Of Bitmap),
                   设置播放速度 As Action(Of Double),
                   Optional 当前旋转提供器值 As Func(Of UInteger) = Nothing,
                   Optional 媒体信息提供器值 As Func(Of 媒体信息) = Nothing,
                   Optional 打开声航值 As Action = Nothing)
        ArgumentNullException.ThrowIfNull(宿主窗口值)
        ArgumentNullException.ThrowIfNull(画面控件值)
        ArgumentNullException.ThrowIfNull(标题栏菜单值)
        ArgumentNullException.ThrowIfNull(尺寸菜单值)
        ArgumentNullException.ThrowIfNull(截图菜单值)
        ArgumentNullException.ThrowIfNull(窗口布局控制器值)
        ArgumentNullException.ThrowIfNull(快照提供器值)
        ArgumentNullException.ThrowIfNull(初始画面尺寸提供器值)
        ArgumentNullException.ThrowIfNull(当前媒体路径提供器值)
        ArgumentNullException.ThrowIfNull(操作提示值)
        ArgumentNullException.ThrowIfNull(原始帧提供器值)
        ArgumentNullException.ThrowIfNull(设置播放速度)

        宿主窗口 = 宿主窗口值
        画面控件 = 画面控件值
        标题栏菜单 = 标题栏菜单值
        尺寸菜单 = 尺寸菜单值
        截图菜单 = 截图菜单值
        窗口布局控制器 = 窗口布局控制器值
        快照提供器 = 快照提供器值
        初始画面尺寸提供器 = 初始画面尺寸提供器值
        当前媒体路径提供器 = 当前媒体路径提供器值
        操作提示 = 操作提示值
        原始帧提供器 = 原始帧提供器值
        当前旋转提供器 = 当前旋转提供器值
        媒体信息提供器 = 媒体信息提供器值
        打开声航 = 打开声航值

        速度菜单 = 创建子菜单()
        For Each 速度 In {0.1R, 0.2R, 0.25R, 0.5R, 0.75R, 1.0R, 1.25R, 1.5R, 1.75R, 2.0R, 3.0R, 4.0R, 5.0R}
            Dim 当前速度 = 速度
            Dim 项 As New LakeUI.ModernContextMenu.ModernMenuItem With {
                .Text = 当前速度.ToString("0.##", CultureInfo.InvariantCulture),
                .Checked = 当前速度 = 1.0R,
                .ToggleCheckOnClick = False,
                .CloseOnClick = True
            }
            AddHandler 项.Click, Sub()
                设置播放速度(当前速度)
                For Each 选项 In 速度菜单.Items
                    选项.Checked = ReferenceEquals(选项, 项)
                Next
                操作提示($"播放速度 {项.Text}")
            End Sub
            速度菜单.Items.Add(项)
        Next
        Dim 位置 = 标题栏菜单.Items.FindIndex(Function(项) 读取菜单文字(项) = "截取当前画面")
        标题栏菜单.Items.Insert(Math.Max(0, 位置 + 1),
            New LakeUI.ModernContextMenu.ModernMenuItem With {.Text = "播放速度", .SubMenu = 速度菜单})

        If 打开声航 IsNot Nothing Then
            Dim 声航项 As New LakeUI.ModernContextMenu.ModernMenuItem With {
                .Text = "声航 · 专业监听",
                .CloseOnClick = True
            }
            AddHandler 声航项.Click, Sub() 打开声航()
            Dim 速度位置 = 标题栏菜单.Items.FindIndex(Function(项) 读取菜单文字(项) = "播放速度")
            标题栏菜单.Items.Insert(Math.Max(0, 速度位置 + 1), 声航项)
            监听菜单 = 创建子菜单()
            监听菜单.Items.Add(监听摘要)
            添加监听操作("停止测试", 监听操作.停止测试)
            添加监听操作("恢复完整节目 · 保留 CUT", 监听操作.恢复节目)
            添加监听操作("切换 DIM", 监听操作.衰减)
            添加监听操作("切换 CUT", 监听操作.切断)
            添加监听操作("重置节目与输出测量", 监听操作.重置测量)
            标题栏菜单.Items.Insert(速度位置 + 2, New LakeUI.ModernContextMenu.ModernMenuItem("监听快捷操作") With {.SubMenu = 监听菜单})
        End If

        挂接菜单()
    End Sub

    Private Function 创建子菜单() As LakeUI.ModernContextMenu
        Return New LakeUI.ModernContextMenu With {
            .AnimationFPS = 尺寸菜单.AnimationFPS,
            .BackColor = 尺寸菜单.BackColor,
            .BackdropBlurRadius = 尺寸菜单.BackdropBlurRadius,
            .BackdropMode = 尺寸菜单.BackdropMode,
            .BackdropNoiseOpacity = 尺寸菜单.BackdropNoiseOpacity,
            .BackdropTintColor = 尺寸菜单.BackdropTintColor,
            .BorderSize = 尺寸菜单.BorderSize,
            .DescriptionFont = CType(尺寸菜单.DescriptionFont.Clone(), Font),
            .DescriptionForeColor = 尺寸菜单.DescriptionForeColor,
            .HoverBackColor = 尺寸菜单.HoverBackColor,
            .HoverRadius = 尺寸菜单.HoverRadius,
            .IconSize = 尺寸菜单.IconSize,
            .ItemHeight = 尺寸菜单.ItemHeight,
            .ItemPadding = 尺寸菜单.ItemPadding,
            .MenuFont = CType(尺寸菜单.MenuFont.Clone(), Font),
            .MenuPadding = 尺寸菜单.MenuPadding,
            .PressedBackColor = 尺寸菜单.PressedBackColor,
            .SeparatorColor = 尺寸菜单.SeparatorColor,
            .SeparatorHeight = 尺寸菜单.SeparatorHeight
        }
    End Function

    Private Sub 添加监听操作(名称 As String, 操作 As 监听操作)
        Dim 项 As New LakeUI.ModernContextMenu.ModernMenuItem(名称) With {.CloseOnClick = True}
        AddHandler 项.Click, Sub() RaiseEvent 请求监听操作(操作)
        监听菜单.Items.Add(项)
    End Sub

    Friend Sub 更新监听摘要(摘要 As String)
        If Not 已释放 AndAlso 监听摘要.Text <> 摘要 Then 监听摘要.Text = 摘要
    End Sub

    Friend Sub 显示监听快捷菜单(来源 As Control, 位置 As Point)
        If Not 已释放 Then 监听菜单?.Show(来源, 位置)
    End Sub

    Friend Sub 应用全局字体(fontName As String)
        If 已释放 Then Return
        Dim 字体名称 = If(String.IsNullOrWhiteSpace(fontName), "Microsoft YaHei UI", fontName.Trim())
        应用菜单字体(标题栏菜单, 字体名称)
    End Sub

    Private Sub 挂接菜单()
        For Each 菜单项 In 标题栏菜单.Items
            Select Case 读取菜单文字(菜单项)
                Case "调整渲染区域大小"
                    菜单项.SubMenu = 尺寸菜单
                Case "截取当前画面"
                    菜单项.SubMenu = 截图菜单
            End Select
        Next

        For Each 菜单项 In 尺寸菜单.Items
            If Not 菜单项.IsSeparator AndAlso Not 菜单项.IsDescription Then
                AddHandler 菜单项.Click, AddressOf 尺寸菜单项_Click
            End If
        Next
        For Each 菜单项 In 截图菜单.Items
            If Not 菜单项.IsSeparator AndAlso Not 菜单项.IsDescription Then
                AddHandler 菜单项.Click, AddressOf 截图菜单项_Click
            End If
        Next
    End Sub

    Private Sub 尺寸菜单项_Click(sender As Object, e As EventArgs)
        If 已释放 Then Return
        Dim 菜单项 = TryCast(sender, LakeUI.ModernContextMenu.ModernMenuItem)
        Dim 菜单文字 = 读取菜单文字(菜单项)
        Dim 快照 = 安全读取快照()
        Dim 原始尺寸 = 取得原始画面尺寸(快照)
        Dim 当前旋转 = If(当前旋转提供器 Is Nothing, 0UI, 当前旋转提供器())
        Dim 显示比例 As Size = Size.Empty
        If (菜单文字 = "基于当前宽度调整高度" OrElse 菜单文字 = "基于当前高度调整宽度") AndAlso
            媒体信息提供器 IsNot Nothing AndAlso 快照 IsNot Nothing Then
            Dim 信息 = 媒体信息提供器()
            Dim 视频流 = 信息?.流?.FirstOrDefault(Function(流) 流.索引 = 快照.当前视频流 AndAlso 流.类型 = "video")
            If 视频流 IsNot Nothing AndAlso 视频流.显示宽高比分子 > 0 AndAlso 视频流.显示宽高比分母 > 0 Then
                显示比例 = New Size(视频流.显示宽高比分子, 视频流.显示宽高比分母)
            End If
        End If
        Dim 目标尺寸 = 解析目标画面尺寸(菜单文字, 原始尺寸, 初始画面尺寸提供器(),
                                     画面控件.ClientSize, 当前旋转, 显示比例)
        If 目标尺寸.IsEmpty Then
            显示错误("无法调整画面大小", "当前菜单选项无效，或媒体没有可用的视频画面。")
            Return
        End If
        窗口布局控制器.调整画面尺寸(目标尺寸, 菜单尺寸使用物理像素(菜单文字))
    End Sub

    Private Sub 截图菜单项_Click(sender As Object, e As EventArgs)
        If 已释放 Then Return
        Dim 菜单项 = TryCast(sender, LakeUI.ModernContextMenu.ModernMenuItem)
        Dim 菜单文字 = 读取菜单文字(菜单项)
        If 宿主窗口.IsDisposed OrElse Not 宿主窗口.IsHandleCreated Then Return
        Try
            宿主窗口.BeginInvoke(Sub() 执行截图菜单项(菜单文字))
        Catch ex As InvalidOperationException
            显示错误("无法截取画面", ex.Message)
        End Try
    End Sub

    Private Sub 执行截图菜单项(菜单文字 As String)
        If 已释放 OrElse 宿主窗口.IsDisposed Then Return
        Try
            Select Case If(菜单文字, String.Empty).Trim()
                Case "剪贴板：原始画面"
                    Using 图像 = 截取原始画面()
                        Clipboard.SetImage(图像)
                    End Using
                    操作提示("原始画面已复制到剪贴板")
                Case "剪贴板：实际渲染"
                    Using 图像 = 截取实际渲染()
                        Clipboard.SetImage(图像)
                    End Using
                    操作提示("实际渲染画面已复制到剪贴板")
                Case "原始画面保存到当前目录"
                    Using 图像 = 截取原始画面()
                        Dim 路径 = 生成截图路径()
                        图像.Save(路径, ImageFormat.Png)
                        操作提示($"画面已保存到 {路径}")
                    End Using
                Case Else
                    显示错误("无法截取画面", "当前截图菜单选项无效。")
            End Select
        Catch ex As Exception
            显示错误("无法截取画面", ex.Message)
        End Try
    End Sub

    ''' <summary>原始画面：优先用内核的离屏回读（真实源分辨率像素，不受遮挡影响）。
    ''' 旧内核才回落到"屏幕抓取后放大"的历史实现。</summary>
    Private Function 截取原始画面() As Bitmap
        Dim 离屏 = 尝试读取离屏帧()
        If 离屏 IsNot Nothing Then Return 离屏

        ' ---- 回落：屏幕抓取 + 放大到源分辨率（旧内核）----
        Dim 快照 = 安全读取快照()
        Dim 原始尺寸 = 取得原始画面尺寸(快照)
        If 原始尺寸.IsEmpty Then Throw New InvalidOperationException("媒体没有可用的视频画面。")

        Dim 视频区域 = 计算视频显示矩形(画面控件.ClientSize, 原始尺寸)
        Using 当前画面 = 截取客户区(视频区域)
            Dim 原始画面 As New Bitmap(原始尺寸.Width, 原始尺寸.Height, PixelFormat.Format32bppArgb)
            Using 图形 = Graphics.FromImage(原始画面)
                图形.CompositingMode = CompositingMode.SourceCopy
                图形.CompositingQuality = CompositingQuality.HighQuality
                图形.InterpolationMode = InterpolationMode.HighQualityBicubic
                图形.PixelOffsetMode = PixelOffsetMode.HighQuality
                图形.DrawImage(当前画面, New Rectangle(Point.Empty, 原始尺寸))
            End Using
            Return 原始画面
        End Using
    End Function

    ''' <summary>读取内核离屏帧；不可用时返回 Nothing。</summary>
    Private Function 尝试读取离屏帧() As Bitmap
        Try
            Return 原始帧提供器()
        Catch ex As ObjectDisposedException
            Return Nothing
        Catch ex As Exception
            Return Nothing
        End Try
    End Function

    Private Function 截取实际渲染() As Bitmap
        Return 截取客户区(画面控件.ClientRectangle)
    End Function

    Private Function 截取客户区(客户区范围 As Rectangle) As Bitmap
        If Not 画面控件.Visible OrElse Not 画面控件.IsHandleCreated OrElse
            客户区范围.Width <= 0 OrElse 客户区范围.Height <= 0 Then
            Throw New InvalidOperationException("当前没有可截取的渲染画面。")
        End If
        Dim 屏幕原点 = 画面控件.PointToScreen(客户区范围.Location)
        Dim 图像 As New Bitmap(客户区范围.Width, 客户区范围.Height, PixelFormat.Format32bppArgb)
        Try
            Using 图形 = Graphics.FromImage(图像)
                图形.CopyFromScreen(屏幕原点, Point.Empty, 客户区范围.Size, CopyPixelOperation.SourceCopy)
            End Using
            Return 图像
        Catch
            图像.Dispose()
            Throw
        End Try
    End Function

    Private Function 生成截图路径() As String
        Dim 媒体路径 = 当前媒体路径提供器()
        Dim 基本名称 = Path.GetFileNameWithoutExtension(媒体路径)
        If String.IsNullOrWhiteSpace(基本名称) Then 基本名称 = "FFF.Player"
        Dim 文件名 = $"{基本名称}_{Date.Now:yyyyMMdd_HHmmss_fff}.png"
        ' 优先存到媒体所在目录（用户找得到）。⚠ 不用 Environment.CurrentDirectory：
        ' 从快捷方式/文件关联启动时它可能是 System32，会导致保存失败或写到意外位置。
        ' 媒体目录不可用时退回"图片"目录，再不行才用当前目录。
        Try
            Dim 媒体目录 = Path.GetDirectoryName(媒体路径)
            If Not String.IsNullOrWhiteSpace(媒体目录) AndAlso Directory.Exists(媒体目录) Then
                Return Path.Combine(媒体目录, 文件名)
            End If
        Catch ex As Exception
        End Try
        Try
            Dim 图片目录 = Environment.GetFolderPath(Environment.SpecialFolder.MyPictures)
            If Not String.IsNullOrWhiteSpace(图片目录) AndAlso Directory.Exists(图片目录) Then
                Return Path.Combine(图片目录, 文件名)
            End If
        Catch ex As Exception
        End Try
        Return Path.Combine(Environment.CurrentDirectory, 文件名)
    End Function

    Private Function 安全读取快照() As 播放器快照
        Try
            Return 快照提供器()
        Catch ex As ObjectDisposedException
            Return Nothing
        End Try
    End Function

    Private Sub 显示错误(标题 As String, 说明 As String)
        If 宿主窗口.IsDisposed Then Return
        LakeUI.ExOverlayMsgBox(宿主窗口, 说明, MsgBoxStyle.Critical Or MsgBoxStyle.OkOnly, 标题)
    End Sub

    Friend Shared Function 解析目标画面尺寸(菜单文字 As String, 原始尺寸 As Size, 初始尺寸 As Size,
                                      Optional 当前尺寸 As Size = Nothing,
                                      Optional 当前旋转 As UInteger = 0UI,
                                      Optional 显示比例 As Size = Nothing) As Size
        Select Case If(菜单文字, String.Empty).Trim()
            Case "设置的初始值"
                Return 有效尺寸或空值(初始尺寸)
            Case "原始视频"
                Return 有效尺寸或空值(原始尺寸)
            Case "基于当前宽度调整高度", "基于当前高度调整宽度"
                If 有效尺寸或空值(原始尺寸).IsEmpty OrElse 有效尺寸或空值(当前尺寸).IsEmpty Then Return Size.Empty
                ' 视频优先使用显示比例（包括非方形像素）；图片或缺少元数据时使用源尺寸。
                Dim 比例尺寸 = If(有效尺寸或空值(显示比例).IsEmpty, 原始尺寸, 显示比例)
                If (当前旋转 And 1UI) <> 0UI Then 比例尺寸 = New Size(比例尺寸.Height, 比例尺寸.Width)
                If 菜单文字.Trim() = "基于当前宽度调整高度" Then
                    Return New Size(当前尺寸.Width, Math.Max(1,
                        CInt(Math.Round(CDbl(当前尺寸.Width) * 比例尺寸.Height / 比例尺寸.Width))))
                End If
                Return New Size(Math.Max(1,
                    CInt(Math.Round(CDbl(当前尺寸.Height) * 比例尺寸.Width / 比例尺寸.Height))), 当前尺寸.Height)
        End Select

        Dim 百分比匹配 = 百分比尺寸格式.Match(If(菜单文字, String.Empty).Trim())
        If 百分比匹配.Success AndAlso Not 原始尺寸.IsEmpty Then
            Dim 百分比 As Double
            If Double.TryParse(百分比匹配.Groups("percent").Value, NumberStyles.AllowDecimalPoint,
                               CultureInfo.InvariantCulture, 百分比) AndAlso 百分比 > 0 Then
                Dim 缩放 = 百分比 / 100.0R
                Return New Size(Math.Max(1, CInt(Math.Round(原始尺寸.Width * 缩放))),
                                Math.Max(1, CInt(Math.Round(原始尺寸.Height * 缩放))))
            End If
        End If

        Dim 原比例匹配 = 原比例尺寸格式.Match(If(菜单文字, String.Empty).Trim())
        If 原比例匹配.Success AndAlso 原始尺寸.Width > 0 AndAlso 原始尺寸.Height > 0 Then
            Dim 值 As Integer
            If Integer.TryParse(原比例匹配.Groups("value").Value, 值) AndAlso 值 > 0 Then
                If String.Equals(原比例匹配.Groups("axis").Value, "宽度", StringComparison.Ordinal) Then
                    Return New Size(值, Math.Max(1, CInt(Math.Round(CDbl(值) * 原始尺寸.Height / 原始尺寸.Width))))
                End If
                Return New Size(Math.Max(1, CInt(Math.Round(CDbl(值) * 原始尺寸.Width / 原始尺寸.Height))), 值)
            End If
        End If

        Dim 固定宽度匹配 = 固定宽度格式.Match(If(菜单文字, String.Empty).Trim())
        If 固定宽度匹配.Success Then
            Dim 宽度, 比例宽度, 比例高度 As Integer
            If Integer.TryParse(固定宽度匹配.Groups("width").Value, 宽度) AndAlso
                Integer.TryParse(固定宽度匹配.Groups("x").Value, 比例宽度) AndAlso
                Integer.TryParse(固定宽度匹配.Groups("y").Value, 比例高度) AndAlso
                宽度 > 0 AndAlso 比例宽度 > 0 AndAlso 比例高度 > 0 Then
                Return New Size(宽度, Math.Max(1, CInt(Math.Round(CDbl(宽度) * 比例高度 / 比例宽度))))
            End If
        End If
        Return Size.Empty
    End Function

    Friend Shared Function 菜单尺寸使用物理像素(菜单文字 As String) As Boolean
        Select Case If(菜单文字, String.Empty).Trim()
            Case "原始视频", "原始宽度 50%", "原始高度 50%",
                 "基于当前宽度调整高度", "基于当前高度调整宽度"
                Return True
            Case Else
                Return False
        End Select
    End Function

    Friend Shared Function 计算视频显示矩形(输出尺寸 As Size, 视频尺寸 As Size) As Rectangle
        If 输出尺寸.Width <= 0 OrElse 输出尺寸.Height <= 0 OrElse
            视频尺寸.Width <= 0 OrElse 视频尺寸.Height <= 0 Then Return Rectangle.Empty
        Dim 宽度 = 输出尺寸.Width
        Dim 高度 = 输出尺寸.Height
        If CLng(输出尺寸.Width) * 视频尺寸.Height <= CLng(输出尺寸.Height) * 视频尺寸.Width Then
            高度 = Math.Max(1, CInt((CLng(输出尺寸.Width) * 视频尺寸.Height + 视频尺寸.Width \ 2) \ 视频尺寸.Width))
        Else
            宽度 = Math.Max(1, CInt((CLng(输出尺寸.Height) * 视频尺寸.Width + 视频尺寸.Height \ 2) \ 视频尺寸.Height))
        End If
        宽度 = Math.Min(宽度, 输出尺寸.Width)
        高度 = Math.Min(高度, 输出尺寸.Height)
        Return New Rectangle((输出尺寸.Width - 宽度) \ 2, (输出尺寸.Height - 高度) \ 2, 宽度, 高度)
    End Function

    Private Shared Function 取得原始画面尺寸(快照 As 播放器快照) As Size
        If 快照 Is Nothing OrElse 快照.视频宽度 = 0 OrElse 快照.视频高度 = 0 OrElse
            快照.视频宽度 > Integer.MaxValue OrElse 快照.视频高度 > Integer.MaxValue Then Return Size.Empty
        Return New Size(CInt(快照.视频宽度), CInt(快照.视频高度))
    End Function

    Private Shared Function 有效尺寸或空值(尺寸 As Size) As Size
        Return If(尺寸.Width > 0 AndAlso 尺寸.Height > 0, 尺寸, Size.Empty)
    End Function

    Private Shared Function 读取菜单文字(菜单项 As LakeUI.ModernContextMenu.ModernMenuItem) As String
        Return If(菜单项?.Text, String.Empty).Trim()
    End Function

    Private Shared Sub 应用菜单字体(菜单 As LakeUI.ModernContextMenu, 字体名称 As String)
        Dim 旧菜单字体 = 菜单.MenuFont
        Dim 旧说明字体 = 菜单.DescriptionFont
        Dim 新菜单字体 = 字体控制.创建菜单字体(字体名称, 旧菜单字体, 10.0F)
        Dim 新说明字体 = 字体控制.创建菜单字体(字体名称, 旧说明字体, 9.0F)
        菜单.MenuFont = 新菜单字体
        菜单.DescriptionFont = 新说明字体
        If 旧菜单字体 IsNot Nothing AndAlso Not ReferenceEquals(旧菜单字体, 新菜单字体) Then 旧菜单字体.Dispose()
        If 旧说明字体 IsNot Nothing AndAlso Not ReferenceEquals(旧说明字体, 新说明字体) Then 旧说明字体.Dispose()
        For Each 菜单项 In 菜单.Items
            If 菜单项.SubMenu IsNot Nothing Then 应用菜单字体(菜单项.SubMenu, 字体名称)
        Next
    End Sub

    Public Sub Dispose() Implements IDisposable.Dispose
        If 已释放 Then Return
        已释放 = True
        For Each 菜单项 In 尺寸菜单.Items
            RemoveHandler 菜单项.Click, AddressOf 尺寸菜单项_Click
        Next
        For Each 菜单项 In 截图菜单.Items
            RemoveHandler 菜单项.Click, AddressOf 截图菜单项_Click
        Next
        监听菜单?.Dispose()
        速度菜单.Dispose()
    End Sub
End Class
