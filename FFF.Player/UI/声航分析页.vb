Option Strict On
Imports System.Runtime.InteropServices
Imports LakeUI

' 单个绘制面；只有可见时才订阅。原生快照只含分析结果，不向 UI 传 PCM。
Friend NotInheritable Class 声航分析页
    Inherits UserControl

    <StructLayout(LayoutKind.Sequential, Pack:=8)>
    Private Structure 分析数据
        Public 大小, 版本, 代次, 声道数, 采样率, 频点数, 点数, 桶数 As UInteger
        Public 序号, 丢块 As ULong
        Public 输出时间, 窗口时间 As Long
        Public 相关度, 频率间隔 As Single
        Public 相关有效, 保留 As UInteger
        <MarshalAs(UnmanagedType.ByValArray, SizeConst:=32)> Public 均方根 As Single()
        <MarshalAs(UnmanagedType.ByValArray, SizeConst:=32)> Public 峰值保持 As Single()
        <MarshalAs(UnmanagedType.ByValArray, SizeConst:=2049)> Public 幅值 As Single()
        <MarshalAs(UnmanagedType.ByValArray, SizeConst:=2049)> Public 频谱保持 As Single()
        <MarshalAs(UnmanagedType.ByValArray, SizeConst:=512)> Public 相位 As Single()
        <MarshalAs(UnmanagedType.ByValArray, SizeConst:=300)> Public 历史峰值 As Single()
        <MarshalAs(UnmanagedType.ByValArray, SizeConst:=300)> Public 历史标志 As UInteger()
        <MarshalAs(UnmanagedType.ByValArray, SizeConst:=300)> Public 历史时间 As Long()
    End Structure

    <DllImport(播放器原生接口.动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Private Shared Function FFF3FP_SetMonitorAnalysis(句柄 As IntPtr, 启用 As UInteger) As Integer
    End Function
    <DllImport(播放器原生接口.动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Private Shared Function FFF3FP_GetMonitorAnalysis(句柄 As IntPtr, <InAttribute, OutAttribute> ByRef 数据 As 分析数据) As Integer
    End Function

    ' Programme 的媒体时间历史与 Output 分析使用独立 ABI，旧内核分别降级。
    <StructLayout(LayoutKind.Sequential, Pack:=8)>
    Private Structure 节目条目
        Public 大小, 版本, 标志, 有效 As UInteger
        Public 序号, 段 As ULong
        Public 桶起点, 首样本, 测量末尾 As Long
        Public 丢块 As ULong
        Public 采样率, 声道数, 覆盖, 保留 As UInteger
        Public 瞬时, 短时, 真峰 As Single
        Public 保留2 As UInteger
    End Structure
    <StructLayout(LayoutKind.Sequential, Pack:=8)>
    Private Structure 节目数据
        Public 大小, 版本, 代次, 标志 As UInteger
        Public 当前段 As ULong
        Public 播放时间 As Long
        Public 最旧序号, 最新序号, 丢块, 无效块, 淘汰桶, 缺口 As ULong
        Public 保留桶, 容量 As UInteger
        Public 当前 As 节目条目
    End Structure
    <StructLayout(LayoutKind.Sequential, Pack:=8)>
    Private Structure 节目分页
        Public 大小, 版本, 容量, 数量 As UInteger
        Public 游标, 段, 截止, 下一游标 As ULong
        Public 最旧序号, 最新序号, 丢块, 无效块, 淘汰桶, 缺口 As ULong
        Public 标志, 代次 As UInteger
    End Structure
    <DllImport(播放器原生接口.动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Private Shared Function FFF3FP_GetMonitorProgrammeSnapshot(句柄 As IntPtr, <InAttribute, OutAttribute> ByRef 快照 As 节目数据) As Integer
    End Function
    <DllImport(播放器原生接口.动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Private Shared Function FFF3FP_ReadMonitorHistory(句柄 As IntPtr, <InAttribute, OutAttribute> ByRef 页 As 节目分页, 条目 As IntPtr) As Integer
    End Function

    Private Const 数据大小 As UInteger = 23576UI
    Private Const 工具高 As Integer = 40
    Private Shared ReadOnly 背景色 As Color = Color.FromArgb(24, 24, 24)
    Private Shared ReadOnly 表面色 As Color = Color.FromArgb(32, 32, 32)
    Private Shared ReadOnly 正文色 As Color = Color.FromArgb(220, 220, 220)
    Private Shared ReadOnly 次字色 As Color = Color.FromArgb(160, 160, 160)
    Private Shared ReadOnly 图表背景刷 As Brush = New SolidBrush(表面色)
    Private Shared ReadOnly 正文画刷 As Brush = New SolidBrush(正文色)
    Private Shared ReadOnly 次字画刷 As Brush = New SolidBrush(次字色)
    Private 输出视图 As Boolean
    Private ReadOnly 模式 As ModernButton = 按钮("Programme 历史", 148)
    Private ReadOnly 段选择 As ModernComboBox = 下拉(124)
    Private ReadOnly 段编号 As New List(Of ULong)()
    Private ReadOnly 节目历史 As New List(Of 节目条目)(9000)
    Private 节目 As New 节目数据 With {.大小 = 184UI, .版本 = 1UI}
    Private 节目句柄 As IntPtr
    Private 分页内存 As IntPtr
    Private 节目不兼容, 正在选段, 正在分页 As Boolean
    Private 节目状态 As String = "等待 Programme PCM"
    Private 上次节目轮询 As Long = -1000
    Private 分页游标, 分页截止, 查看段 As ULong
    Private 跟随播放 As Boolean = True
    Private 查看末尾秒 As Double
    Private 查看跨度秒 As Double = 60
    Private 拖动起点 As Integer = -1
    Private 拖动末尾秒 As Double
    Private 节目图区域 As Rectangle
    Private ReadOnly 当前句柄 As Func(Of IntPtr)
    Private ReadOnly 时钟 As New System.Windows.Forms.Timer With {.Interval = 50}
    Private 已订阅 As IntPtr
    Private 不兼容 As Boolean
    Private 状态 As String = "等待输出 PCM"
    Private 数据 As New 分析数据 With {
        .大小 = 数据大小, .版本 = 1UI, .均方根 = New Single(31) {}, .峰值保持 = New Single(31) {},
        .幅值 = New Single(2048) {}, .频谱保持 = New Single(2048) {}, .相位 = New Single(511) {},
        .历史峰值 = New Single(299) {}, .历史标志 = New UInteger(299) {}, .历史时间 = New Long(299) {}}
    Private 最近更新 As Long

    Private Shared Function 按钮(text As String, width As Integer) As ModernButton
        Return New ModernButton With {.Text = text, .AutoSize = False, .Size = New Size(width, 32), .BackColor = Color.Transparent,
            .BackColor1 = 表面色, .BorderColor = 表面色, .BorderSize = 0, .BorderRadius = 5,
            .HoverBackColor1 = Color.FromArgb(40, 220, 220, 220), .PressedBackColor1 = Color.FromArgb(80, 220, 220, 220),
            .ForeColor = 正文色, .Margin = New Padding(3, 1, 3, 1)}
    End Function

    Private Shared Function 下拉(width As Integer) As ModernComboBox
        Return New ModernComboBox With {.Size = New Size(width, 32), .Editable = False, .BackColor = Color.Transparent,
            .BackColor1 = 表面色, .ForeColor = 正文色, .BorderColor = Color.FromArgb(64, 64, 64),
            .BorderColorFocus = Color.OliveDrab, .BorderSize = 1, .BorderRadius = 5,
            .Margin = New Padding(3, 1, 3, 1)}
    End Function

    Friend Sub New(取句柄 As Func(Of IntPtr))
        当前句柄 = 取句柄
        DoubleBuffered = True
        ResizeRedraw = True
        Dock = DockStyle.Fill
        BackColor = 背景色
        ForeColor = 正文色
        不兼容 = Marshal.SizeOf(Of 分析数据)() <> CInt(数据大小)
        节目不兼容 = Marshal.SizeOf(Of 节目条目)() <> 96 OrElse Marshal.SizeOf(Of 节目数据)() <> 184 OrElse Marshal.SizeOf(Of 节目分页)() <> 104
        分页内存 = Marshal.AllocHGlobal(512 * 96)
        Dim 工具 As New FlowLayoutPanel With {.Dock = DockStyle.Top, .Height = 工具高, .WrapContents = False, .BackColor = 背景色, .Padding = New Padding(4, 1, 4, 1)}
        Dim 返回播放 = 按钮("跟随播放", 96)
        返回播放.BackColor1 = Color.OliveDrab
        Dim 放大 = 按钮("＋", 38)
        Dim 缩小 = 按钮("−", 38)
        工具.Controls.AddRange(New Control() {模式, 段选择, 返回播放, 放大, 缩小})
        Controls.Add(工具)
        AddHandler 模式.Click, Sub()
                                  输出视图 = Not 输出视图
                                  模式.Text = If(输出视图, "Output 分析", "Programme 历史")
                                   段选择.Enabled = Not 输出视图
                                   模式.BackColor1 = If(输出视图, Color.OliveDrab, 表面色)
                                  If Not 输出视图 Then 退订()
                                  刷新数据(Me, EventArgs.Empty)
                              End Sub
        AddHandler 返回播放.Click, Sub()
                                      跟随播放 = True
                                      选择段(节目.当前段)
                                      Invalidate()
                                  End Sub
        AddHandler 放大.Click, Sub() 缩放(0.5)
        AddHandler 缩小.Click, Sub() 缩放(2.0)
        AddHandler 段选择.SelectedIndexChanged, Sub()
                                                   If 正在选段 OrElse 段选择.SelectedIndex < 0 Then Return
                                                   查看段 = 段编号(段选择.SelectedIndex)
                                                   跟随播放 = 查看段 = 节目.当前段
                                                   查看末尾秒 = 段末尾秒(查看段)
                                                   Invalidate()
                                               End Sub
        AddHandler 时钟.Tick, AddressOf 刷新数据
        AddHandler VisibleChanged, AddressOf 同步可见性
        AddHandler HandleCreated, AddressOf 同步可见性
        AddHandler HandleDestroyed, AddressOf 隐藏页面
    End Sub

    Private Sub 同步可见性(sender As Object, e As EventArgs)
        If IsDisposed OrElse Disposing Then Return
        If Visible AndAlso IsHandleCreated Then
            刷新数据(sender, e)
            If Not (不兼容 AndAlso 节目不兼容) Then 时钟.Start()
        Else
            隐藏页面(sender, e)
        End If
    End Sub

    Private Sub 隐藏页面(sender As Object, e As EventArgs)
        时钟.Stop()
        退订()
    End Sub

    Private Sub 退订()
        Dim 旧句柄 = 已订阅
        已订阅 = IntPtr.Zero
        状态 = "等待输出 PCM"
        If 旧句柄 = IntPtr.Zero Then Return
        Try
            ' 旧会话可能已经销毁；不得用缓存的失效指针调用内核。
            If 当前句柄() = 旧句柄 Then FFF3FP_SetMonitorAnalysis(旧句柄, 0UI)
        Catch ex As Exception When TypeOf ex Is TypeLoadException OrElse TypeOf ex Is DllNotFoundException OrElse
                                   TypeOf ex Is BadImageFormatException OrElse TypeOf ex Is ObjectDisposedException
        End Try
    End Sub

    Protected Overrides Sub Dispose(disposing As Boolean)
        If disposing Then
            RemoveHandler Me.HandleDestroyed, AddressOf 隐藏页面
            RemoveHandler Me.VisibleChanged, AddressOf 同步可见性
            RemoveHandler Me.HandleCreated, AddressOf 同步可见性
            时钟.Stop()
            退订()
            时钟.Dispose()
            If 分页内存 <> IntPtr.Zero Then
                Marshal.FreeHGlobal(分页内存)
                分页内存 = IntPtr.Zero
            End If
        End If
        MyBase.Dispose(disposing)
    End Sub

    Private Sub 刷新数据(sender As Object, e As EventArgs)
        If IsDisposed OrElse Disposing Then Return
        Try
            Dim 宿主 = FindForm()
            If Not Visible OrElse 宿主 Is Nothing OrElse 宿主.WindowState = FormWindowState.Minimized Then
                退订()
                Return
            End If
            Dim 句柄 = 当前句柄()
            If 句柄 <> 节目句柄 Then 重置节目(句柄)
            If 句柄 <> 已订阅 Then 退订()
            If 句柄 = IntPtr.Zero Then
                状态 = "无活动播放会话"
                节目状态 = 状态
                Return
            End If
            If Not 输出视图 Then
                If 已订阅 <> IntPtr.Zero Then 退订()
                刷新节目(句柄)
                Return
            End If
            If 不兼容 Then Return
            If 已订阅 = IntPtr.Zero Then
                If FFF3FP_SetMonitorAnalysis(句柄, 1UI) <> 0 Then
                    状态 = "当前输出无法启用分析"
                    Return
                End If
                已订阅 = 句柄
                最近更新 = Environment.TickCount64
            End If
            Dim 旧序号 = 数据.序号, 旧代次 = 数据.代次
            数据.大小 = 数据大小
            数据.版本 = 1UI
            If FFF3FP_GetMonitorAnalysis(句柄, 数据) <> 0 OrElse 数据.序号 = 0 Then
                状态 = "等待输出 PCM · 暂停或码流直通时没有新数据"
                Return
            End If
            If 数据.版本 <> 1UI OrElse 数据.大小 <> 数据大小 OrElse 数据.声道数 > 32UI OrElse
               数据.声道数 = 0 OrElse 数据.频点数 > 2049UI OrElse 数据.点数 > 256UI OrElse 数据.桶数 > 300UI Then
                不兼容 = True
                Return
            End If
            If 旧序号 <> 数据.序号 OrElse 旧代次 <> 数据.代次 Then 最近更新 = Environment.TickCount64
            状态 = If(Environment.TickCount64 - 最近更新 > 1000, "输出未更新 · 等待 PCM", "")
        Catch ex As Exception When TypeOf ex Is TypeLoadException OrElse TypeOf ex Is DllNotFoundException OrElse TypeOf ex Is BadImageFormatException
            不兼容 = True
        Catch ex As ObjectDisposedException
            已订阅 = IntPtr.Zero
            状态 = "播放会话已关闭"
        Finally
            If 不兼容 AndAlso 输出视图 Then
                退订()
                状态 = "当前内核不支持输出分析，请更新配套版本"
            End If
            If 不兼容 AndAlso 节目不兼容 Then 时钟.Stop()
            Invalidate()
        End Try
    End Sub

    Private Sub 清空节目历史()
        节目历史.Clear()
        段编号.Clear()
        正在选段 = True
        段选择.Items.Clear()
        正在选段 = False
        分页游标 = 0
        分页截止 = 0
        正在分页 = False
        查看段 = 0
        查看末尾秒 = 0
        跟随播放 = True
    End Sub

    Private Sub 重置节目(句柄 As IntPtr)
        节目句柄 = 句柄
        清空节目历史()
        节目 = New 节目数据 With {.大小 = 184UI, .版本 = 1UI}
        节目状态 = "等待 Programme PCM"
        上次节目轮询 = -1000
    End Sub

    Private Sub 刷新节目(句柄 As IntPtr)
        If 节目不兼容 Then
            节目状态 = "当前内核不支持 Programme 媒体时间历史，请更新配套版本"
            Return
        End If
        If Environment.TickCount64 - 上次节目轮询 < 100 Then Return
        上次节目轮询 = Environment.TickCount64
        Try
            Dim 新节目 As New 节目数据 With {.大小 = 184UI, .版本 = 1UI}
            If FFF3FP_GetMonitorProgrammeSnapshot(句柄, 新节目) <> 0 Then
                节目状态 = "Programme 快照暂不可用"
                Return
            End If
            If 新节目.大小 <> 184UI OrElse 新节目.版本 <> 1UI OrElse 新节目.容量 <> 9000UI OrElse 新节目.保留桶 > 9000UI Then
                节目不兼容 = True
                节目状态 = "Programme 历史格式不兼容，请更新配套版本"
                Return
            End If
            If 新节目.代次 <> 节目.代次 Then 清空节目历史()
            节目 = 新节目
            ' 每次追到分页截止后，从最后序号减一重读尾桶；EOS 可原地修订 TP。
            If Not 正在分页 Then
                分页游标 = If(节目历史.Count = 0, 0UL, 节目历史(节目历史.Count - 1).序号 - 1UL)
                分页截止 = 0
            End If
            For 批 = 0 To 1
                Dim 页 As New 节目分页 With {.大小 = 104UI, .版本 = 1UI, .容量 = 512UI, .游标 = 分页游标, .截止 = 分页截止}
                If FFF3FP_ReadMonitorHistory(句柄, 页, 分页内存) <> 0 Then
                    节目状态 = "Programme 历史暂不可用"
                    Return
                End If
                If 页.大小 <> 104UI OrElse 页.版本 <> 1UI OrElse 页.数量 > 512UI Then
                    节目不兼容 = True
                    节目状态 = "Programme 分页格式不兼容，请更新配套版本"
                    Return
                End If
                If 页.代次 <> 节目.代次 Then
                    清空节目历史()
                    节目状态 = "Programme 段已更新，正在重新读取"
                    Return
                End If
                合并节目页(页)
                分页游标 = 页.下一游标
                分页截止 = 页.截止
                正在分页 = (页.标志 And 1UI) <> 0
                If Not 正在分页 Then Exit For
            Next
            更新段选择()
            If 跟随播放 Then
                选择段(节目.当前段)
                If 节目.播放时间 <> Long.MinValue Then 查看末尾秒 = 节目.播放时间 / 10000000.0
            End If
            节目状态 = If(节目.保留桶 = 0, "Programme 尚未测量 · 码流直通或无 PCM 时无读数", "")
        Catch ex As Exception When TypeOf ex Is TypeLoadException OrElse TypeOf ex Is DllNotFoundException OrElse TypeOf ex Is BadImageFormatException
            节目不兼容 = True
            节目状态 = "当前内核不支持 Programme 媒体时间历史，请更新配套版本"
        Catch ex As ObjectDisposedException
            节目句柄 = IntPtr.Zero
            节目状态 = "播放会话已关闭"
        End Try
    End Sub

    Private Sub 合并节目页(页 As 节目分页)
        Dim 移除 = 0
        While 移除 < 节目历史.Count AndAlso 节目历史(移除).序号 < 页.最旧序号
            移除 += 1
        End While
        If 移除 > 0 Then 节目历史.RemoveRange(0, 移除)
        For i = 0 To CInt(页.数量) - 1
            Dim 项 = Marshal.PtrToStructure(Of 节目条目)(IntPtr.Add(分页内存, i * 96))
            If 项.大小 <> 96UI OrElse 项.版本 <> 1UI OrElse 项.序号 = 0 OrElse 项.段 = 0 Then Continue For
            If 节目历史.Count > 0 AndAlso 节目历史(节目历史.Count - 1).序号 = 项.序号 Then
                节目历史(节目历史.Count - 1) = 项
            ElseIf 节目历史.Count = 0 OrElse 项.序号 > 节目历史(节目历史.Count - 1).序号 Then
                If 节目历史.Count = 9000 Then 节目历史.RemoveAt(0)
                节目历史.Add(项)
            End If
        Next
    End Sub

    Private Sub 更新段选择()
        Dim 新段 As New List(Of ULong)()
        For Each 项 In 节目历史
            If 新段.Count = 0 OrElse 新段(新段.Count - 1) <> 项.段 Then 新段.Add(项.段)
        Next
        If 节目.当前段 <> 0 AndAlso Not 新段.Contains(节目.当前段) Then 新段.Add(节目.当前段)
        If 新段.SequenceEqual(段编号) Then Return
        段编号.Clear()
        段编号.AddRange(新段)
        正在选段 = True
        段选择.Items.Clear()
        For Each 段 In 段编号
            段选择.Items.Add($"段 {段}")
        Next
        段选择.SelectedIndex = 段编号.IndexOf(查看段)
        正在选段 = False
    End Sub

    Private Sub 选择段(段 As ULong)
        查看段 = 段
        正在选段 = True
        段选择.SelectedIndex = 段编号.IndexOf(段)
        正在选段 = False
    End Sub

    Private Function 可显示(项 As 节目条目) As Boolean
        Return 项.段 = 查看段 AndAlso (查看段 <> 节目.当前段 OrElse
            (节目.播放时间 <> Long.MinValue AndAlso 项.测量末尾 <= 节目.播放时间))
    End Function

    Private Function 段末尾秒(段 As ULong) As Double
        For i = 节目历史.Count - 1 To 0 Step -1
            Dim 项 = 节目历史(i)
            If 项.段 = 段 AndAlso (段 <> 节目.当前段 OrElse 项.测量末尾 <= 节目.播放时间) Then Return 项.测量末尾 / 10000000.0
        Next
        Return If(节目.播放时间 = Long.MinValue, 0, 节目.播放时间 / 10000000.0)
    End Function

    Private Sub 限制视口()
        Dim 最早 = Double.PositiveInfinity, 最晚 = Double.NegativeInfinity
        For Each 项 In 节目历史
            If Not 可显示(项) Then Continue For
            最早 = Math.Min(最早, 项.桶起点 / 10000000.0)
            最晚 = Math.Max(最晚, 项.测量末尾 / 10000000.0)
        Next
        If Double.IsInfinity(最早) Then Return
        查看末尾秒 = Math.Clamp(查看末尾秒, Math.Min(最早 + 查看跨度秒, 最晚), 最晚)
    End Sub

    Private Sub 缩放(倍率 As Double)
        查看跨度秒 = Math.Clamp(查看跨度秒 * 倍率, 5.0, 900.0)
        If Not 跟随播放 Then 限制视口()
        Invalidate()
    End Sub

    Protected Overrides Sub OnMouseDown(e As MouseEventArgs)
        MyBase.OnMouseDown(e)
        If 输出视图 OrElse e.Button <> MouseButtons.Left OrElse Not 节目图区域.Contains(e.Location) Then Return
        Focus()
        Capture = True
        拖动起点 = e.X
        拖动末尾秒 = 查看末尾秒
        跟随播放 = False
    End Sub

    Protected Overrides Sub OnMouseMove(e As MouseEventArgs)
        MyBase.OnMouseMove(e)
        If 拖动起点 < 0 OrElse 节目图区域.Width <= 0 Then Return
        查看末尾秒 = 拖动末尾秒 - (e.X - 拖动起点) * 查看跨度秒 / 节目图区域.Width
        限制视口()
        Invalidate()
    End Sub

    Protected Overrides Sub OnMouseUp(e As MouseEventArgs)
        MyBase.OnMouseUp(e)
        拖动起点 = -1
        Capture = False
    End Sub

    Protected Overrides Sub OnMouseWheel(e As MouseEventArgs)
        MyBase.OnMouseWheel(e)
        If 输出视图 Then Return
        If (ModifierKeys And Keys.Control) <> Keys.None Then
            缩放(If(e.Delta > 0, 0.5, 2.0))
        Else
            跟随播放 = False
            查看末尾秒 -= Math.Sign(e.Delta) * 查看跨度秒 * 0.15
            限制视口()
            Invalidate()
        End If
    End Sub

    Private Shared Function 高度比(振幅 As Single) As Single
        Return CSng(Math.Clamp(1 + 20 * Math.Log10(Math.Max(0.000001, CDbl(振幅))) / 96, 0.0, 1.0))
    End Function

    Protected Overrides Sub OnPaint(e As PaintEventArgs)
        MyBase.OnPaint(e)
        If Not 输出视图 Then
            绘制节目(e.Graphics)
            Return
        End If
        Dim 保存 = e.Graphics.Save()
        Try
            e.Graphics.TranslateTransform(0, 工具高)
            绘制输出(e.Graphics)
        Finally
            e.Graphics.Restore(保存)
        End Try
    End Sub

    Private Shared Function 节目读数(项 As 节目条目, 有效位 As UInteger, 值 As Single, 单位 As String) As String
        Return If((项.有效 And 有效位) <> 0, $"{值:F1} {单位}", "—（未测量 / 窗口未满）")
    End Function

    Private Sub 绘制节目(g As Graphics)
        Dim 行 = Font.Height + 6, 边 = 行, 宽 = ClientSize.Width - 2 * 边
        Dim 顶 = 工具高 + 边
        If 宽 <= 0 Then Return
        g.DrawString("Programme · 媒体时间 · 监听增益 / 变速前", Font, 正文画刷, 边, 顶)
        If 节目状态 <> "" Then
            g.DrawString(节目状态, Font, 次字画刷, New RectangleF(边, 顶 + 行, 宽, 3 * 行))
        Else
            Dim 有当前 = (节目.标志 And 1UI) <> 0 AndAlso (节目.标志 And (32UI Or 64UI)) = 0
            Dim 当前项 = If(有当前, 节目.当前, New 节目条目())
            Dim 播放 = If(节目.播放时间 = Long.MinValue, "—", $"{节目.播放时间 / 10000000.0:F2} s")
            g.DrawString($"当前段 {节目.当前段} · 播放 {播放} · M {节目读数(当前项, 1UI, 当前项.瞬时, "LUFS")} · S {节目读数(当前项, 2UI, 当前项.短时, "LUFS")} · TP {节目读数(当前项, 4UI, 当前项.真峰, "dBTP")}", Font, 正文画刷, 边, 顶 + 行)
        End If
        Dim 说明 = If(正在分页, "正在载入历史 · ", "") & If((节目.标志 And 2UI) <> 0, "播放头之后的测量尚未显示 · ", "") &
                   If((节目.标志 And 128UI) <> 0, "精确读数缓存已淘汰旧块 · ", "")
        g.DrawString($"{说明}保留 {节目.保留桶}/9000 桶 · 丢块 {节目.丢块} · 无效 {节目.无效块} · 缺口 {节目.缺口} · 淘汰 {节目.淘汰桶}", Font, 次字画刷, 边, 顶 + 2 * 行)
        Dim 底 = ClientSize.Height - 3 * 行, 图顶 = 顶 + 4 * 行
        If 宽 < 18 * 行 OrElse 底 - 图顶 < 5 * 行 Then
            节目图区域 = Rectangle.Empty
            g.DrawString("请放大窗口查看 Programme 历史", Font, 次字画刷, 边, 顶 + 3 * 行)
            Return
        End If
        Dim 图左 = 边 + 3 * 行, 图宽 = 宽 - 3 * 行
        Dim 图高 = (底 - 图顶 - 2 * 行) \ 2, 峰顶 = 图顶 + 图高 + 2 * 行
        节目图区域 = Rectangle.FromLTRB(图左, 图顶, 图左 + 图宽, 峰顶 + 图高)
        g.FillRectangle(图表背景刷, 图左, 图顶, 图宽, 图高)
        g.FillRectangle(图表背景刷, 图左, 峰顶, 图宽, 图高)
        For db = -60 To 0 Step 20
            Dim y = 图顶 + CInt(-db / 70.0 * 图高)
            g.DrawLine(Pens.DimGray, 图左, y, 图左 + 图宽, y)
            g.DrawString(db.ToString(), Font, 次字画刷, 边, y)
        Next
        For db = -60 To 0 Step 20
            Dim y = 峰顶 + CInt((6 - db) / 66.0 * 图高)
            g.DrawLine(Pens.DimGray, 图左, y, 图左 + 图宽, y)
            g.DrawString(db.ToString(), Font, 次字画刷, 边, y - 行 \ 2)
        Next
        g.DrawString("青 M / 金 S · LUFS", Font, 次字画刷, 图左, 图顶 - 行)
        g.DrawString("TP · dBTP（跨桶块显示保守峰值）", Font, 次字画刷, 图左, 峰顶 - 行)
        Dim 开始秒 = 查看末尾秒 - 查看跨度秒
        Dim 上个M As Point?, 上个S As Point?, 上个末尾 As Long = Long.MinValue
        Dim 存在 As Boolean
        For Each 项 In 节目历史
            If Not 可显示(项) Then Continue For
            Dim t = 项.测量末尾 / 10000000.0
            If t < 开始秒 OrElse t > 查看末尾秒 Then Continue For
            存在 = True
            Dim x = 图左 + CInt((t - 开始秒) / 查看跨度秒 * (图宽 - 1))
            If (项.标志 And (1UI Or 4UI Or 16UI Or 32UI)) <> 0 OrElse (上个末尾 <> Long.MinValue AndAlso 项.首样本 > 上个末尾 + 2000) Then
                上个M = Nothing
                上个S = Nothing
                g.DrawLine(Pens.Gray, x, 图顶, x, 峰顶 + 图高)
            End If
            If (项.有效 And 1UI) <> 0 Then
                Dim 点 As New Point(x, 图顶 + CInt((1 - Math.Clamp((项.瞬时 + 70.0) / 70.0, 0.0, 1.0)) * 图高))
                If 上个M.HasValue Then g.DrawLine(Pens.Turquoise, 上个M.Value, 点)
                g.FillRectangle(Brushes.Turquoise, 点.X, 点.Y, 2, 2)
                上个M = 点
            Else
                上个M = Nothing
            End If
            If (项.有效 And 2UI) <> 0 Then
                Dim 点 As New Point(x, 图顶 + CInt((1 - Math.Clamp((项.短时 + 70.0) / 70.0, 0.0, 1.0)) * 图高))
                If 上个S.HasValue Then g.DrawLine(Pens.Gold, 上个S.Value, 点)
                g.FillRectangle(Brushes.Gold, 点.X, 点.Y, 2, 2)
                上个S = 点
            Else
                上个S = Nothing
            End If
            If (项.有效 And 4UI) <> 0 Then
                Dim y = 峰顶 + CInt(Math.Clamp((6 - 项.真峰) / 66.0, 0.0, 1.0) * 图高)
                g.DrawLine(If(项.真峰 >= 0, Pens.Tomato, Pens.Turquoise), x, 峰顶 + 图高, x, y)
            End If
            If (项.标志 And 2UI) <> 0 Then g.DrawLine(Pens.SlateGray, x, 峰顶 + 图高 - 3, x, 峰顶 + 图高)
            上个末尾 = 项.测量末尾
        Next
        If Not 存在 Then g.DrawString("此范围尚无已播放的 Programme 测量", Font, 次字画刷, 图左, 图顶 + 行)
        If 查看段 = 节目.当前段 AndAlso 节目.播放时间 <> Long.MinValue Then
            Dim x = 图左 + CInt((节目.播放时间 / 10000000.0 - 开始秒) / 查看跨度秒 * (图宽 - 1))
            If x >= 图左 AndAlso x < 图左 + 图宽 Then g.DrawLine(Pens.WhiteSmoke, x, 图顶, x, 峰顶 + 图高)
        End If
        g.DrawString($"段 {查看段} · {开始秒:F1} → {查看末尾秒:F1} s · {If(跟随播放, "跟随播放", "历史回看")} · 拖动/滚轮平移 · Ctrl+滚轮缩放", Font, 次字画刷, 边, 底 + 行 \ 2)
        g.DrawString("灰线：缺口/无效 · 底部灰点：部分覆盖 · 仅含已测量 PCM；非整节目离线报告", Font, 次字画刷, 边, 底 + 行 + 行 \ 2)
    End Sub

    Private Sub 绘制输出(g As Graphics)
        Dim 行 = Font.Height + 6, 边 = 行
        Dim 宽 = ClientSize.Width - 2 * 边, 高 = ClientSize.Height - 工具高 - 2 * 边
        If 宽 <= 0 OrElse 高 <= 0 Then Return
        If 状态 <> "" Then
            g.DrawString(状态, Font, 次字画刷, New RectangleF(边, 边, 宽, 高))
            Return
        End If
        g.DrawString($"提交输出  {数据.输出时间 / 10000000.0:F2} s  ·  {数据.采样率} Hz / {数据.声道数} ch  ·  丢块 {数据.丢块}  ·  非媒体时间", Font, 正文画刷, 边, 边)
        If 宽 < 18 * 行 OrElse 高 < 12 * 行 Then
            g.DrawString("请放大窗口查看分析图", Font, 次字画刷, 边, 边 + 行)
            Return
        End If
        Dim 图高 = (高 - 7 * 行) \ 2, 图宽 = 宽 * 2 \ 3 - 行
        Dim 顶 = 边 + 3 * 行, 右 = 边 + 图宽 + 行
        Dim 右宽 = 宽 - 图宽 - 行
        Dim 下 = 顶 + 图高 + 2 * 行
        Dim 相关 = If(数据.相关有效 <> 0, 数据.相关度.ToString("+0.000;-0.000;0.000"), "—")
        g.DrawString($"通道 1 · Hann 4096 · {数据.频率间隔:F2} Hz/格 · −96…0 dBFS", Font, 次字画刷, 边, 顶 - 行)
        g.DrawString($"通道 1/2 相关度  {相关}", Font, 次字画刷, 右, 顶 - 行)
        g.DrawString("样本峰值 · 红：满幅  蓝：静音候选  灰：缺口", Font, 次字画刷, 边, 下 - 行)
        g.DrawString("通道 RMS / 峰值保持", Font, 次字画刷, 右, 下 - 行)
        For Each y In {顶, 下}
            g.FillRectangle(图表背景刷, 边, y, 图宽, 图高)
            g.FillRectangle(图表背景刷, 右, y, 右宽, 图高)
        Next
        If 数据.频点数 > 1 Then
            Dim 上限 = 数据.采样率 / 2.0, 对数 = Math.Log(上限 / 20.0)
            For k = 1 To CInt(数据.频点数) - 1
                Dim 频率 = k * CDbl(数据.频率间隔)
                If 频率 < 20 Then Continue For
                Dim x = 边 + CInt((图宽 - 1) * Math.Log(频率 / 20) / 对数)
                g.DrawLine(Pens.SteelBlue, x, 顶 + 图高, x, 顶 + 图高 - CInt(图高 * 高度比(数据.频谱保持(k))))
                g.DrawLine(Pens.Turquoise, x, 顶 + 图高, x, 顶 + 图高 - CInt(图高 * 高度比(数据.幅值(k))))
            Next
            g.DrawString($"20 Hz  →  {上限 / 1000:F1} kHz（对数） · 蓝色保持", Font, 次字画刷, 边, 顶 + 图高)
        Else
            g.DrawString("等待完整分析窗", Font, 次字画刷, 边, 顶)
        End If
        Dim 中横 = 右 + 右宽 \ 2, 中纵 = 顶 + 图高 \ 2, 半径 = Math.Min(右宽, 图高) \ 2
        g.DrawLine(Pens.DimGray, 右, 中纵, 右 + 右宽, 中纵)
        g.DrawLine(Pens.DimGray, 中横, 顶, 中横, 顶 + 图高)
        For i = 0 To CInt(数据.点数) - 1
            Dim 左值 = Math.Clamp(数据.相位(2 * i), -1.0F, 1.0F), 右值 = Math.Clamp(数据.相位(2 * i + 1), -1.0F, 1.0F)
            g.FillRectangle(Brushes.Turquoise, 中横 + CInt((左值 - 右值) * 半径 / 2), 中纵 - CInt((左值 + 右值) * 半径 / 2), 2, 2)
        Next
        If 数据.桶数 > 0 Then
            Dim 起点 = 数据.历史时间(0), 跨度 = Math.Max(1000000L, 数据.输出时间 - 起点)
            For i = 0 To CInt(数据.桶数) - 1
                Dim x = 边 + CInt(图宽 * CDbl(数据.历史时间(i) - 起点) / 跨度)
                Dim 标记 = 数据.历史标志(i)
                Dim 笔 = If((标记 And 1UI) <> 0, Pens.Tomato, If((标记 And 2UI) <> 0, Pens.DeepSkyBlue, Pens.Turquoise))
                g.DrawLine(笔, x, 下 + 图高, x, 下 + 图高 - Math.Max(3, CInt(图高 * 高度比(数据.历史峰值(i)))))
                If (标记 And 4UI) <> 0 Then g.DrawLine(Pens.Gray, x, 下, x, 下 + 图高 \ 3)
            Next
            g.DrawString($"{起点 / 10000000.0:F1} → {数据.输出时间 / 10000000.0:F1} s · 含提交补零，非节目质检", Font, 次字画刷, 边, 下 + 图高)
        End If
        Dim 格宽 = 右宽 / CDbl(数据.声道数)
        For c = 0 To CInt(数据.声道数) - 1
            Dim x = 右 + CInt(c * 格宽), w = Math.Max(1, CInt(格宽) - 2)
            Dim h = CInt(图高 * 高度比(数据.均方根(c))), y = 下 + 图高 - CInt(图高 * 高度比(数据.峰值保持(c)))
            g.FillRectangle(Brushes.Teal, x, 下 + 图高 - h, w, h)
            g.DrawLine(Pens.Gold, x, y, x + w, y)
            If 格宽 > 行 Then g.DrawString((c + 1).ToString(), Font, 次字画刷, x, 下 + 图高)
        Next
    End Sub
End Class
