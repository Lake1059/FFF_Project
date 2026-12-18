Imports System.Threading
Imports System.Threading.Tasks

Public Class Form播放列表

    <Runtime.InteropServices.DllImport("user32.dll")>
    Private Shared Function GetDpiForWindow(hwnd As IntPtr) As UInteger
    End Function

    Private 列表数据 As 播放列表
    Private 播放请求 As Action(Of Integer)
    Private 当前媒体路径提供器 As Func(Of String)
    Private 显示项目 As New List(Of 播放列表项)()
    Private 正在刷新 As Boolean
    ''' 【2026-12-18 播放列表第二列】路径 → 时长文本。"未知/失败"记空串负缓存：
    ''' 本窗口生命周期内同一路径不重复探测，避免每次列表变化都砸一遍磁盘。
    Private ReadOnly 时长文本缓存 As New Dictionary(Of String, String)(StringComparer.OrdinalIgnoreCase)
    Private ReadOnly 时长探测锁 As New Object
    ''' 每一轮后台探测独占一个版本号；新列表变化叠版使旧轮在下一个路径边界退出
    ''' （已完成的缓存保留，任务结束而非中断）。
    Private 时长探测版本 As Integer
    Private Const 时长列富余像素 As Integer = 12

    Friend Sub 连接(数据 As 播放列表, 请求播放 As Action(Of Integer), 当前媒体路径 As Func(Of String))
        ArgumentNullException.ThrowIfNull(数据)
        ArgumentNullException.ThrowIfNull(请求播放)
        ArgumentNullException.ThrowIfNull(当前媒体路径)
        If 列表数据 IsNot Nothing Then RemoveHandler 列表数据.列表变化, AddressOf 列表数据_列表变化
        列表数据 = 数据
        播放请求 = 请求播放
        当前媒体路径提供器 = 当前媒体路径
        AddHandler 列表数据.列表变化, AddressOf 列表数据_列表变化
        刷新列表()
    End Sub

    Friend Sub 显示窗口(宿主 As Form)
        更新出现位置(宿主)
        If Not Visible Then
            If 宿主 Is Nothing Then Show() Else Show(宿主)
            更新出现位置(宿主)
        Else
            Activate()
            BringToFront()
        End If
    End Sub

    Friend Sub 应用字体(fontName As String)
        字体控制.设置控件字体(fontName, Me, Nothing, True)
    End Sub

    Private Sub Form播放列表_Load(sender As Object, e As EventArgs) Handles Me.Load
        Form1.ThisIsYourWindow1.Attach(Me)
        AllowDrop = True
        ModernPanel1.AllowDrop = True
        Panel1.AllowDrop = True
        UltraDetailListView1.AllowDrop = True
        UltraDetailListView1.AllowDragReorder = True
        UltraDetailListView1.AllowColumnResize = False
        更新列表列宽()
        MCB_播放模式.SelectedIndex = 播放模式到选项(If(列表数据?.播放模式, 列表播放模式.顺序播放))
        应用字体(设置.实例对象.字体)
    End Sub

    Private Sub UltraDetailListView1_SizeChanged(sender As Object, e As EventArgs) Handles UltraDetailListView1.SizeChanged
        更新列表列宽()
    End Sub

    Private Sub Form播放列表_DpiChanged(sender As Object, e As DpiChangedEventArgs) Handles Me.DpiChanged
        If IsHandleCreated Then BeginInvoke(AddressOf 更新列表列宽)
    End Sub

    Friend Sub 更新列表列宽()
        If UltraDetailListView1.Columns.Count = 0 OrElse UltraDetailListView1.ClientSize.Width <= 0 Then Return
        Dim DPI = Math.Max(1, UltraDetailListView1.DeviceDpi)
        If UltraDetailListView1.IsHandleCreated Then
            Dim 窗口DPI = CInt(GetDpiForWindow(UltraDetailListView1.Handle))
            If 窗口DPI > 0 Then DPI = 窗口DPI
        End If
        Dim 总列宽 = 计算列表列宽(
            UltraDetailListView1.ClientSize.Width, UltraDetailListView1.Padding.Horizontal,
            UltraDetailListView1.BorderSize, UltraDetailListView1.BorderRadius, DPI)
        If UltraDetailListView1.Columns.Count >= 2 Then
            ' 两列布局：时长列按最长已有时长文本取宽、贴右；文件名列吃掉剩余宽度。
            Dim 时长列宽 = 计算时长列宽(测量最长时长文本宽度(DPI), UltraDetailListView1.ItemPadding.Horizontal, DPI)
            Dim 双列 = 计算双列列宽(总列宽, 时长列宽)
            UltraDetailListView1.Columns(0).Width = 双列.文件名列宽
            UltraDetailListView1.Columns(1).Width = 双列.时长列
        Else
            UltraDetailListView1.Columns(0).Width = 总列宽
        End If
    End Sub

    ''' <summary>
    ''' 量最长已有时长文本的像素宽。走 LakeUI 公开的 DirectWrite 测量入口
    ''' （D3D_TextInterop.MeasureWidth，与 UltraDetailListView 单元格文本绘制同一管线，
    ''' 内部带测量缓存），宿主不必再维护一套近似 GDI 宽度。
    ''' </summary>
    Private Function 测量最长时长文本宽度(DPI As Integer) As Integer
        Dim 字体 As Font = UltraDetailListView1.Font
        If 字体 Is Nothing Then Return 0
        Dim 最长 As Integer = 0
        Dim 比例 As Single = CSng(DPI) / 96.0F
        For Each 行 In UltraDetailListView1.Items
            If 行.SubItems.Count > 1 AndAlso Not String.IsNullOrEmpty(行.SubItems(1).Text) Then
                最长 = Math.Max(最长, LakeUI.D3D_TextInterop.MeasureWidth(行.SubItems(1).Text, 字体, 比例))
            End If
        Next
        Return 最长
    End Function

    ''' <summary>
    ''' 时长列文本：不足 1 小时 m:ss，超过 h:mm:ss（与 Form1 续播提示的
    ''' 格式化播放进度 同口径）。时长为零或未知回空串——时长列本来就是可缺省信息。
    ''' </summary>
    Friend Shared Function 格式化时长文本(时长100纳秒 As Long) As String
        If 时长100纳秒 <= 0 Then Return ""
        Dim 总秒 = 时长100纳秒 \ TimeSpan.TicksPerSecond
        Dim 时 = 总秒 \ 3600L
        Dim 分 = (总秒 Mod 3600L) \ 60L
        Dim 秒 = 总秒 Mod 60L
        If 时 > 0 Then
            Return 时.ToString() & ":" & 分.ToString("00") & ":" & 秒.ToString("00")
        End If
        Return 分.ToString() & ":" & 秒.ToString("00")
    End Function

    ''' <summary>
    ''' 时长列宽 = 最长文本宽度 + 单元格水平内边距 + 固定富余。绘制侧单元格文本从
    ''' 列内左边距起画（列宽 - 项内边距.水平 = 可用文本宽），所以覆盖这两项后富余
    ''' 吸收 DirectWrite 取整误差，并让最长的时长文本不贴死列表右缘。
    ''' DPI 取整口径与控件内部对 Padding 的缩放一致（CInt(值 × 比例)）。
    ''' </summary>
    Friend Shared Function 计算时长列宽(最长文本宽度 As Integer, 水平内边距 As Integer, DPI As Integer) As Integer
        If DPI <= 0 Then Throw New ArgumentOutOfRangeException(NameOf(DPI))
        If 水平内边距 < 0 Then Throw New ArgumentOutOfRangeException(NameOf(水平内边距))
        Dim DPI比例 = CSng(DPI) / 96.0F
        Dim 缩放 = Function(逻辑值 As Integer) CInt(逻辑值 * DPI比例)
        Return Math.Max(1, 最长文本宽度 + 缩放(水平内边距) + 缩放(时长列富余像素))
    End Function

    ''' <summary>
    ''' 总列宽在"文件名 / 时长"两列间的分配：时长列取自适应宽度、贴右；
    ''' 但至多压到总宽一半，保证文件名列始终保底可见（时长超过这半截由
    ''' 单元格省略号截断，不能反过来把文件名挤成一条缝）。
    ''' </summary>
    Friend Shared Function 计算双列列宽(总列宽 As Integer, 时长列宽 As Integer) As (文件名列宽 As Integer, 时长列 As Integer)
        If 总列宽 <= 0 Then Throw New ArgumentOutOfRangeException(NameOf(总列宽))
        Dim 时长 = Math.Min(Math.Max(1, 时长列宽), 总列宽)
        时长 = Math.Min(时长, Math.Max(1, 总列宽 \ 2))
        Return (Math.Max(1, 总列宽 - 时长), 时长)
    End Function

    Private Function 取得时长文本(路径 As String) As String
        If 路径 Is Nothing Then Return ""
        SyncLock 时长探测锁
            Dim 文本 As String = Nothing
            If 时长文本缓存.TryGetValue(路径, 文本) Then Return 文本
        End SyncLock
        Return ""
    End Function

    ''' <summary>
    ''' 后台逐个探测未缓存路径的时长并回填第二列。经原生可选导出（旧内核返回 Nothing，
    ''' 这时整个时长列保持空白）。每批 16 个回填一次界面，拖动窗口/换列表都不间断显示。
    ''' </summary>
    Private Sub 启动时长探测()
        If Not 播放器原生接口.支持媒体时长探测 OrElse 显示项目.Count = 0 Then Return
        Dim 待探测 As String()
        SyncLock 时长探测锁
            待探测 = 显示项目.Select(Function(x) x.路径).
                           Where(Function(路径) Not 时长文本缓存.ContainsKey(路径)).
                           Distinct(StringComparer.OrdinalIgnoreCase).ToArray()
        End SyncLock
        If 待探测.Length = 0 Then Return
        Dim 版本 = Interlocked.Increment(时长探测版本)
        Task.Run(Sub()
                     Dim 批次 As New List(Of KeyValuePair(Of String, String))
                     For Each 路径 In 待探测
                         If Volatile.Read(时长探测版本) <> 版本 Then Return
                         Dim 时长 = 播放器原生接口.探测媒体时长(路径)
                         批次.Add(New KeyValuePair(Of String, String)(路径, 格式化时长文本(If(时长, 0L))))
                         If 批次.Count >= 16 Then
                             Dim 快照 = 批次.ToArray()
                             批次.Clear()
                             If Not 投递时长批次(快照) Then Return
                         End If
                     Next
                     If 批次.Count > 0 Then 投递时长批次(批次.ToArray())
                 End Sub)
    End Sub

    ''' <summary>把一批路径—时长文本投递回 UI 线程。窗体在投递期销毁则放弃本轮。</summary>
    Private Function 投递时长批次(批次 As KeyValuePair(Of String, String)()) As Boolean
        Try
            If IsDisposed OrElse Not IsHandleCreated Then Return False
            BeginInvoke(Sub()
                            If IsDisposed Then Return
                            应用时长批次(批次)
                        End Sub)
            Return True
        Catch ex As InvalidOperationException
            ' 句柄在投递过程中销毁；本轮到此为止。缓存保留，后续刷新仍能显示已知时长。
            Return False
        End Try
    End Function

    ''' <summary>
    ''' 合并路径—时长文本缓存并按路径回填可见行（按 Tag 找行，列表已变化时
    ''' 自然只更新还在显示的路径）。不按探测轮次核验旧批：缓存以路径为键，
    ''' 晚到的批次只覆盖同一路径的同类结果，不会被错行套到新列表上。
    ''' </summary>
    Friend Sub 应用时长批次(批次 As KeyValuePair(Of String, String)())
        If IsDisposed Then Return
        SyncLock 时长探测锁
            For Each 对 In 批次
                时长文本缓存(对.Key) = 对.Value
            Next
        End SyncLock
        Dim 有更新 As Boolean = False
        For Each 行 In UltraDetailListView1.Items
            Dim 项目 = TryCast(行.Tag, 播放列表项)
            If 项目 Is Nothing OrElse 行.SubItems.Count <= 1 Then Continue For
            Dim 文本 As String = 取得时长文本(项目.路径)
            If 行.SubItems(1).Text <> 文本 Then
                行.SubItems(1).Text = 文本
                有更新 = True
            End If
        Next
        If Not 有更新 Then Return
        UltraDetailListView1.RefreshItems()
        ' 列宽由最长已知时长文本决定：每批回填后重算，时长列始终贴右且不被截断。
        更新列表列宽()
    End Sub

    Friend Shared Function 计算列表列宽(客户区宽度 As Integer, 水平内边距 As Integer,
                                  边框宽度 As Integer, 圆角半径 As Integer, DPI As Integer) As Integer
        If DPI <= 0 Then Throw New ArgumentOutOfRangeException(NameOf(DPI))
        Dim DPI比例 = CSng(DPI) / 96.0F
        Dim 边界内缩 = CInt(Math.Max(边框宽度 * DPI比例, 圆角半径 * DPI比例 / 2.0F))
        Return Math.Max(1, 客户区宽度 - 水平内边距 - 边界内缩 * 2)
    End Function

    Private Sub 列表数据_列表变化(sender As Object, e As EventArgs)
        If IsDisposed Then Return
        If InvokeRequired Then
            BeginInvoke(Sub() 列表数据_列表变化(sender, e))
            Return
        End If
        Dim 新项目 = 列表数据.取得项目().ToList()
        If 显示项目.Count = 新项目.Count AndAlso
            显示项目.Select(Function(x) x.路径).SequenceEqual(
                新项目.Select(Function(x) x.路径), StringComparer.OrdinalIgnoreCase) Then
            更新正在播放项()
            Return
        End If
        刷新列表(新项目)
    End Sub

    Private Sub 刷新列表(Optional 新项目 As List(Of 播放列表项) = Nothing)
        If 列表数据 Is Nothing Then Return
        Dim 原选中项目 = TryCast(UltraDetailListView1.SelectedItem?.Tag, 播放列表项)
        Dim 原选中路径 = 原选中项目?.路径
        正在刷新 = True
        Try
            显示项目 = If(新项目, 列表数据.取得项目().ToList())
            Dim 正在播放路径 = 取得当前媒体路径()
            UltraDetailListView1.BeginUpdate()
            Try
                UltraDetailListView1.Items.Clear()
                For Each 项目 In 显示项目
                    Dim 文字项 As New LakeUI.UltraDetailListView.ListSubItem(IO.Path.GetFileName(项目.路径)) With {
                        .ForeColor = If(路径相同(项目.路径, 正在播放路径), Color.YellowGreen, Color.Empty)
                    }
                    UltraDetailListView1.Items.Add(New LakeUI.UltraDetailListView.ListItem({
                        文字项,
                        New LakeUI.UltraDetailListView.ListSubItem(取得时长文本(项目.路径))
                    }) With {.Tag = 项目})
                Next
            Finally
                UltraDetailListView1.EndUpdate()
            End Try
            If 原选中路径 IsNot Nothing Then
                Dim 索引 = 显示项目.FindIndex(Function(x) String.Equals(x.路径, 原选中路径, StringComparison.OrdinalIgnoreCase))
                UltraDetailListView1.SelectedIndex = 索引
                If 索引 >= 0 Then UltraDetailListView1.EnsureVisible(索引)
            End If
            ' 时长列宽由"最长已有时长文本"决定：上屏时先按已缓存文本算一次，
            ' 探测结果回填后再算（见 应用时长批次）。
            更新列表列宽()
            启动时长探测()
        Finally
            正在刷新 = False
        End Try
    End Sub

    Friend Sub 更新正在播放项()
        If 正在刷新 OrElse IsDisposed Then Return
        Dim 正在播放路径 = 取得当前媒体路径()
        For Each 行 In UltraDetailListView1.Items
            Dim 项目 = TryCast(行.Tag, 播放列表项)
            If 行.SubItems.Count > 0 Then
                行.SubItems(0).ForeColor = If(项目 IsNot Nothing AndAlso 路径相同(项目.路径, 正在播放路径),
                                              Color.YellowGreen, Color.Empty)
            End If
        Next
        UltraDetailListView1.RefreshItems()
    End Sub

    Private Sub MB_加载_Click(sender As Object, e As EventArgs) Handles MB_加载.Click
        Using 对话框 As New OpenFileDialog With {
            .CheckFileExists = True,
            .Filter = "M3U8 播放列表|*.m3u8",
            .RestoreDirectory = True,
            .Title = "加载播放列表"
        }
            If 对话框.ShowDialog(Me) <> DialogResult.OK Then Return
            Try
                列表数据.导入M3U8(对话框.FileName)
            Catch ex As Exception
                显示错误("无法加载播放列表", ex.Message)
            End Try
        End Using
    End Sub

    Private Sub MB_保存_Click(sender As Object, e As EventArgs) Handles MB_保存.Click
        Using 对话框 As New SaveFileDialog With {
            .AddExtension = True,
            .DefaultExt = "m3u8",
            .Filter = "M3U8 播放列表|*.m3u8",
            .OverwritePrompt = True,
            .RestoreDirectory = True,
            .Title = "保存播放列表"
        }
            If 对话框.ShowDialog(Me) <> DialogResult.OK Then Return
            Try
                列表数据.导出M3U8(对话框.FileName)
            Catch ex As Exception
                显示错误("无法保存播放列表", ex.Message)
            End Try
        End Using
    End Sub

    Private Sub MB_添加_Click(sender As Object, e As EventArgs) Handles MB_添加.Click
        Using 对话框 As New OpenFileDialog With {
            .CheckFileExists = True,
            .Filter = "所有文件|*.*",
            .Multiselect = True,
            .RestoreDirectory = True,
            .Title = "添加媒体文件"
        }
            If 对话框.ShowDialog(Me) <> DialogResult.OK Then Return
            Try
                For Each 路径 In 对话框.FileNames
                    列表数据.添加(路径)
                Next
            Catch ex As Exception
                显示错误("无法添加媒体", ex.Message)
            End Try
        End Using
    End Sub

    Private Sub MB_移除_Click(sender As Object, e As EventArgs) Handles MB_移除.Click
        Dim 索引集合 = UltraDetailListView1.SelectedItems.
            Select(Function(x) 显示项目.IndexOf(TryCast(x.Tag, 播放列表项))).
            Where(Function(x) x >= 0).OrderByDescending(Function(x) x).ToArray()
        For Each 索引 In 索引集合
            If 索引 >= 0 AndAlso 索引 < 列表数据.数量 Then 列表数据.移除(索引)
        Next
    End Sub

    Private Sub MB_定位_Click(sender As Object, e As EventArgs) Handles MB_定位.Click
        Dim 当前路径 = 取得当前媒体路径()
        Dim 索引 = 显示项目.FindIndex(Function(x) 路径相同(x.路径, 当前路径))
        If 索引 < 0 OrElse 索引 >= UltraDetailListView1.Items.Count Then Return
        UltraDetailListView1.SelectedIndex = 索引
        UltraDetailListView1.EnsureVisible(索引)
    End Sub

    Private Sub UltraDetailListView1_ItemDoubleClick(sender As Object, e As LakeUI.UltraDetailListView.ListItemEventArgs) Handles UltraDetailListView1.ItemDoubleClick
        Dim 项目 = TryCast(e.Item?.Tag, 播放列表项)
        Dim 索引 = If(项目 Is Nothing, -1, 显示项目.IndexOf(项目))
        If 索引 >= 0 Then 播放请求(索引)
    End Sub

    Private Sub UltraDetailListView1_ItemOrderChanged(sender As Object, e As EventArgs) Handles UltraDetailListView1.ItemOrderChanged
        If 正在刷新 Then Return
        Dim 新顺序 = UltraDetailListView1.Items.Select(Function(x) TryCast(x.Tag, 播放列表项)).
            Where(Function(x) x IsNot Nothing).ToList()
        If 新顺序.Count <> 显示项目.Count Then Return
        显示项目 = 新顺序
        列表数据.按路径顺序重排(显示项目.Select(Function(x) x.路径))
    End Sub

    Private Sub UltraDetailListView1_AfterLabelEdit(sender As Object, e As LakeUI.UltraDetailListView.LabelEditEventArgs) Handles UltraDetailListView1.AfterLabelEdit
        e.CancelEdit = True
    End Sub

    Private Sub 播放列表_DragEnter(sender As Object, e As DragEventArgs) Handles Me.DragEnter, ModernPanel1.DragEnter, Panel1.DragEnter, UltraDetailListView1.DragEnter
        e.Effect = If(e.Data IsNot Nothing AndAlso e.Data.GetDataPresent(DataFormats.FileDrop),
                      DragDropEffects.Copy, DragDropEffects.None)
    End Sub

    Private Async Sub 播放列表_DragDrop(sender As Object, e As DragEventArgs) Handles Me.DragDrop, ModernPanel1.DragDrop, Panel1.DragDrop, UltraDetailListView1.DragDrop
        Dim 路径 = TryCast(e.Data?.GetData(DataFormats.FileDrop), String())
        If 路径 Is Nothing OrElse 路径.Length = 0 Then Return
        Try
            Dim 文件 = Await 媒体路径.扫描打开路径Async(路径)
            If Not IsDisposed Then 列表数据.添加多个(筛选拖入媒体(文件))
        Catch ex As TimeoutException
            If Not IsDisposed Then 显示错误("无法添加网络媒体", "网络目录扫描超过 10 秒，已停止等待。")
        Catch ex As Exception
            If Not IsDisposed Then 显示错误("无法添加媒体", ex.Message)
        End Try
    End Sub

    Friend Shared Function 枚举拖入媒体(路径 As IEnumerable(Of String)) As IEnumerable(Of String)
        Return 筛选拖入媒体(媒体路径.展开打开路径(路径))
    End Function

    Private Shared Function 筛选拖入媒体(路径 As IEnumerable(Of String)) As IEnumerable(Of String)
        Return 路径.Where(Function(x) 播放列表.是支持的媒体文件(x) OrElse 光盘路径.是光盘路径(x))
    End Function

    Private Function 取得当前媒体路径() As String
        Try
            Return If(当前媒体路径提供器?.Invoke(), String.Empty)
        Catch ex As ObjectDisposedException
            Return String.Empty
        End Try
    End Function

    Private Shared Function 路径相同(左 As String, 右 As String) As Boolean
        Return Not String.IsNullOrEmpty(左) AndAlso Not String.IsNullOrEmpty(右) AndAlso
            String.Equals(左, 右, StringComparison.OrdinalIgnoreCase)
    End Function

    Private Sub 更新出现位置(宿主 As Form)
        If 宿主 Is Nothing OrElse 宿主.IsDisposed Then Return
        StartPosition = FormStartPosition.Manual
        If 宿主.WindowState = FormWindowState.Maximized OrElse Form1.ThisIsYourWindow1.IsFullScreen(宿主) Then
            Bounds = 计算居中显示边界(宿主.Bounds, Width, MinimumSize.Height)
        Else
            Bounds = 计算普通窗口边界(宿主.Bounds, Width, MinimumSize.Height,
                                     Screen.FromControl(宿主).WorkingArea)
        End If
    End Sub

    Friend Shared Function 计算普通窗口边界(宿主边界 As Rectangle, 窗口宽度 As Integer, 最小窗口高度 As Integer,
                                      屏幕工作区 As Rectangle) As Rectangle
        If 屏幕工作区.Width <= 0 OrElse 屏幕工作区.Height <= 0 Then
            Throw New ArgumentOutOfRangeException(NameOf(屏幕工作区))
        End If
        Dim 贴靠边界 = 计算贴靠边界(宿主边界, 窗口宽度)
        If 贴靠边界.Right <= 屏幕工作区.Right Then Return 贴靠边界
        Return 计算居中显示边界(宿主边界, 窗口宽度, 最小窗口高度)
    End Function

    Friend Shared Function 计算居中显示边界(宿主边界 As Rectangle, 窗口宽度 As Integer,
                                      最小窗口高度 As Integer) As Rectangle
        If 最小窗口高度 <= 0 Then Throw New ArgumentOutOfRangeException(NameOf(最小窗口高度))
        Dim 窗口高度 = Math.Max(最小窗口高度, 宿主边界.Height * 3 \ 4)
        Return 计算居中边界(宿主边界, New Size(窗口宽度, 窗口高度))
    End Function

    Friend Shared Function 计算贴靠边界(宿主边界 As Rectangle, 窗口宽度 As Integer) As Rectangle
        If 宿主边界.Width <= 0 OrElse 宿主边界.Height <= 0 Then Throw New ArgumentOutOfRangeException(NameOf(宿主边界))
        If 窗口宽度 <= 0 Then Throw New ArgumentOutOfRangeException(NameOf(窗口宽度))
        Return New Rectangle(宿主边界.Right, 宿主边界.Top, 窗口宽度, 宿主边界.Height)
    End Function

    Friend Shared Function 计算居中边界(宿主边界 As Rectangle, 窗口大小 As Size) As Rectangle
        If 宿主边界.Width <= 0 OrElse 宿主边界.Height <= 0 Then Throw New ArgumentOutOfRangeException(NameOf(宿主边界))
        If 窗口大小.Width <= 0 OrElse 窗口大小.Height <= 0 Then Throw New ArgumentOutOfRangeException(NameOf(窗口大小))
        Return New Rectangle(宿主边界.Left + (宿主边界.Width - 窗口大小.Width) \ 2,
                             宿主边界.Top + (宿主边界.Height - 窗口大小.Height) \ 2,
                             窗口大小.Width, 窗口大小.Height)
    End Function

    Private Sub MCB_播放模式_SelectedIndexChanged(sender As Object, e As EventArgs) Handles MCB_播放模式.SelectedIndexChanged
        If 正在刷新 OrElse 列表数据 Is Nothing Then Return
        Select Case MCB_播放模式.SelectedIndex
            Case 0 : 列表数据.播放模式 = 列表播放模式.顺序播放
            Case 1 : 列表数据.播放模式 = 列表播放模式.单项循环
            Case 2 : 列表数据.播放模式 = 列表播放模式.列表循环
            Case 3 : 列表数据.播放模式 = 列表播放模式.随机播放
        End Select
    End Sub

    Private Shared Function 播放模式到选项(模式 As 列表播放模式) As Integer
        Select Case 模式
            Case 列表播放模式.单项循环 : Return 1
            Case 列表播放模式.列表循环 : Return 2
            Case 列表播放模式.随机播放 : Return 3
            Case Else : Return 0
        End Select
    End Function

    Private Sub 显示错误(标题 As String, 内容 As String)
        LakeUI.ExOverlayMsgBox(Me, 内容, MsgBoxStyle.Critical Or MsgBoxStyle.OkOnly, 标题)
    End Sub

    Private Sub Form播放列表_FormClosing(sender As Object, e As FormClosingEventArgs) Handles Me.FormClosing
        If e.CloseReason = CloseReason.UserClosing Then
            e.Cancel = True
            Hide()
        End If
    End Sub

    Private Sub Form播放列表_FormClosed(sender As Object, e As FormClosedEventArgs) Handles Me.FormClosed
        If 列表数据 IsNot Nothing Then RemoveHandler 列表数据.列表变化, AddressOf 列表数据_列表变化
    End Sub
End Class
