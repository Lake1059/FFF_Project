Option Strict On
Imports 监听操作 = FFF.Player.播放器画面菜单控制器.监听操作

' 主窗保留唯一的播放控制器、打开入口和释放顺序。此处接入主音量、菜单、状态提示和跳转。
Partial Public Class Form1
    Private ReadOnly 声航状态钟 As New Global.System.Windows.Forms.Timer With {.Interval = 400}
    Private ReadOnly 声航状态钮 As New LakeUI.ModernButton With {
        .Dock = DockStyle.Right, .Visible = False, .AutoSize = False,
        .BackColor = Color.Transparent, .BackColor1 = Color.FromArgb(48, 65, 73),
        .HoverBackColor1 = Color.FromArgb(60, 90, 100), .BorderSize = 0,
        .ForeColor = Color.White, .Margin = New Padding(0), .Padding = New Padding(0)}

    Private Sub 安装本体监听(sender As Object, e As EventArgs) Handles Me.Shown
        If 正在关闭 OrElse 播放控制器 Is Nothing OrElse 画面菜单控制器 Is Nothing Then Return
        If 声航控制器 Is Nothing Then 声航控制器 = New 播放器声航控制器(Me, Function() 播放控制器?.取当前句柄())
        声航控制器.当前文件 = Function() If(播放控制器?.当前媒体路径, String.Empty)
        声航控制器.读取主音量 = AddressOf 读取本体主音量
        声航控制器.写入主音量 = AddressOf 写入本体主音量
        声航控制器.跳转 = Sub(秒)
                         If Not Double.IsFinite(秒) OrElse 秒 < 0 OrElse 秒 >= TimeSpan.MaxValue.TotalSeconds OrElse
                             Not 处理系统媒体跳转(TimeSpan.FromSeconds(秒)) Then
                             Throw New InvalidOperationException("当前媒体无法跳转，请等待播放会话就绪。")
                         End If
                     End Sub
        AddHandler 画面菜单控制器.请求监听操作, AddressOf 执行监听操作
        AddHandler 声航状态钮.Click, Sub(按钮, 参数) 打开声航模式()
        AddHandler 声航状态钮.MouseUp, Sub(按钮, 参数) 显示声航快捷菜单(按钮, 参数)
        Dim 容器 = ETB_音量条.Parent
        容器.Controls.Add(声航状态钮)
        容器.Controls.SetChildIndex(声航状态钮, 容器.Controls.GetChildIndex(ETB_音量条))
        AddHandler 声航状态钟.Tick, Sub(按钮, 参数) 刷新本体监听()
        声航状态钟.Start()
        刷新本体监听()
    End Sub

    Private Function 读取本体主音量() As Single
        If 正在关闭 OrElse IsDisposed OrElse Disposing OrElse 播放控制器 Is Nothing Then Return Single.NaN
        Dim 值 = 播放控制器.音量
        Return If(Single.IsFinite(值) AndAlso 值 >= 0.0F AndAlso 值 <= 1.0F, 值, Single.NaN)
    End Function

    Private Function 写入本体主音量(值 As Single) As Boolean
        If 正在关闭 OrElse IsDisposed OrElse Disposing OrElse 播放控制器 Is Nothing OrElse
            Not Single.IsFinite(值) OrElse 值 < 0.0F OrElse 值 > 1.0F Then Return False
        Dim 目标 = 播放控制器
        Dim 原静音 = 目标.静音
        Try
            目标.设置音量(值)
        Finally
            ' 设置音量的正值会解除静音；参考音量召回必须保留原主静音。
            If 目标.静音 <> 原静音 Then 目标.切换静音()
        End Try
        Return 目标.音量 = 值 AndAlso 目标.静音 = 原静音
    End Function

    Private Sub 显示声航快捷菜单(sender As Object, e As MouseEventArgs)
        If e.Button = MouseButtons.Right Then 画面菜单控制器?.显示监听快捷菜单(声航状态钮, e.Location)
    End Sub

    ' 即使监听窗口从未打开，设备偏好和紧急操作也对当前会话生效。
    Private Function 使用监听会话(执行 As Func(Of IntPtr, Boolean)) As Boolean
        If 正在关闭 OrElse 播放控制器 Is Nothing Then Return False
        Dim 句柄 = 播放控制器.取当前句柄()
        If 句柄 Is Nothing OrElse 句柄.IsInvalid OrElse 句柄.IsClosed Then Return False
        Dim 已借用 As Boolean
        Try
            句柄.DangerousAddRef(已借用)
            Return 执行(句柄.DangerousGetHandle())
        Catch ex As ObjectDisposedException
            Return False
        Finally
            If 已借用 Then 句柄.DangerousRelease()
        End Try
    End Function

    Private Sub 刷新本体监听()
        If 正在关闭 OrElse IsDisposed OrElse Disposing Then Return
        声航控制器?.同步订阅()
        Dim s As New 声航监听快照
        Dim 设备摘要 = String.Empty
        Dim 设备简称 = String.Empty
        Dim 成功 = 使用监听会话(Function(player)
                               声航监听.恢复偏好(player)
                               If Not 声航监听.读取(player, s) Then Return False
                               设备摘要 = 设备监听摘要(player, s, 设备简称)
                               Return True
                           End Function)
        Dim 摘要 = If(成功, s.摘要, If(播放控制器.是否有媒体, "监听接口不可用", "未打开媒体"))
        If 设备摘要.Length > 0 Then 摘要 &= " · " & 设备摘要
        Dim 元素 = 声航控制器.元素试听摘要()
        If 元素.Length > 0 Then 摘要 &= " · 元素" & 元素
        画面菜单控制器.更新监听摘要(摘要)
        ' 临时试听优先显示；设备处理和声学状态在声航窗口关闭后仍保留入口。
        Dim 简称 = 监听短提示(s, 元素)
        If 简称.Length = 0 Then 简称 = 设备简称
        Dim 显示 = 简称.Length > 0
        If 显示 Then
            声航状态钮.Width = LogicalToDeviceUnits(68)
            声航状态钮.Text = 简称
            声航状态钮.ToolTipText = 摘要 & " · 左键打开声航，右键快捷操作"
            声航状态钮.BackColor1 = If(s.testing <> 0UI OrElse s.cut <> 0UI,
                Color.FromArgb(142, 55, 45), Color.FromArgb(48, 65, 73))
        End If
        声航状态钮.Visible = 显示
    End Sub

    Private Shared Function 设备监听摘要(player As IntPtr, monitor As 声航监听快照, ByRef 简称 As String) As String
        简称 = String.Empty
        If Not monitor.可监听 Then Return String.Empty
        ' 定时器只读小快照；同代次及 PCM 格式同时匹配后才展示实际状态。
        Dim 项 As New List(Of String)()
        Dim p As New 声航设备快照
        If 声航设备.读取处理快照(player, p) AndAlso p.generation = monitor.generation AndAlso
            p.sampleRate = monitor.sampleRate AndAlso p.channels = monitor.channels AndAlso p.channelMask = monitor.channelMask Then
            If p.enabled <> 0UI Then
                简称 = "设备 " & If(p.targetBranch = 0UI, "A", "B")
                项.Add(声航设备.摘要(p))
                Dim 匹配名 = {"关闭", "测量中", "已锁定", "无效"}
                Dim 状态名 = If(p.matchState < CUInt(匹配名.Length), 匹配名(CInt(p.matchState)), "未知")
                项.Add("同段 RMS " & 状态名)
            ElseIf p.preparingRequest <> 0UI Then
                项.Add($"设备处理关闭 · 新配置 #{p.preparingRequest} 准备中")
                简称 = "设备准备"
            End If
            If p.failedRequest <> 0UI AndAlso p.failedRequest = p.requestId Then
                项.Add($"设备配置 #{p.failedRequest} 准备失败")
                If 简称.Length = 0 Then 简称 = "设备失败"
            End If
        End If
        Dim a As New 声航声学快照
        If 声航设备.读取声学快照(player, a) AndAlso a.generation = monitor.generation AndAlso a.sampleRate = monitor.sampleRate Then
            If a.sofaActive <> 0UI Then
                项.Add("SOFA 实际启用")
                If 简称.Length = 0 Then 简称 = "SOFA"
            ElseIf a.sofaRequested <> 0UI Then
                项.Add(If(a.sofaReady <> 0UI, "SOFA 已准备 · 当前未启用", "SOFA 未就绪 · 参数化回退"))
                If 简称.Length = 0 Then 简称 = "SOFA待用"
            End If
            If a.sofaReprepareRequired <> 0UI Then 项.Add("SOFA 需要重新准备")
            If a.preparingRequest <> 0UI Then
                项.Add($"声学配置 #{a.preparingRequest} 准备中")
                If 简称.Length = 0 Then 简称 = "声学准备"
            ElseIf a.failedRequest <> 0UI AndAlso a.failedRequest = a.requestId Then
                项.Add($"声学配置 #{a.failedRequest} 准备失败")
                If 简称.Length = 0 Then 简称 = "声学失败"
            End If
            If a.sofaRequested <> 0UI OrElse a.failedRequest = a.requestId AndAlso a.failedRequest <> 0UI Then
                Dim 原因 = 声航设备.读取文本(a.reason)
                If 原因.Length > 0 Then 项.Add(原因)
            End If
            If Single.IsFinite(a.yawDegrees) AndAlso Single.IsFinite(a.pitchDegrees) AndAlso Single.IsFinite(a.rollDegrees) AndAlso
                (a.yawDegrees <> 0.0F OrElse a.pitchDegrees <> 0.0F OrElse a.rollDegrees <> 0.0F) Then
                项.Add($"手动姿态 {a.yawDegrees:0.#}/{a.pitchDegrees:0.#}/{a.rollDegrees:0.#}°")
                If 简称.Length = 0 Then 简称 = "手动姿态"
            End If
        End If
        Return String.Join(" · ", 项)
    End Function

    Private Shared Function 监听短提示(s As 声航监听快照, 元素 As String) As String
        If s.testing <> 0UI Then Return "测试中"
        If s.cut <> 0UI Then Return "CUT"
        If s.dimDb < 0 Then Return "DIM"
        If s.soloMask <> 0UI Then Return "独听"
        If s.muteMask <> 0UI Then Return "静音"
        If s.mode <> 0UI Then Return 声航监听.模式名(s.mode)
        Return If(元素.Length = 0, String.Empty, 元素.Split("·"c)(0).Trim())
    End Function

    Private Sub 执行监听操作(操作 As 监听操作)
        If 正在关闭 OrElse 声航控制器 Is Nothing Then Return
        Dim 成功 As Boolean
        Select Case 操作
            Case 监听操作.停止测试
                成功 = 声航控制器.停止测试()
            Case 监听操作.切断
                成功 = 使用监听会话(AddressOf 声航监听.切换CUT)
            Case 监听操作.衰减
                成功 = 使用监听会话(AddressOf 声航监听.切换DIM)
            Case 监听操作.恢复节目
                ' 两条路径都要执行；不可因其中一个回执失败而跳过另一个。
                成功 = 使用监听会话(AddressOf 声航监听.清除试听) And 声航控制器.清除元素试听()
            Case 监听操作.重置测量
                成功 = 使用监听会话(AddressOf 声航监听.重置测量)
        End Select
        刷新本体监听()
        信息图层呈现器?.显示操作信息(If(成功, "声航 · 操作已提交", "声航 · 操作失败，请检查播放状态与输出设备"),
            If(成功, &HFF69DF8BUI, &HFFFFAA66UI))
    End Sub

    Private Sub 释放声航提示(sender As Object, e As EventArgs) Handles Me.Disposed
        声航状态钟.Dispose()
        If 画面菜单控制器 IsNot Nothing Then RemoveHandler 画面菜单控制器.请求监听操作, AddressOf 执行监听操作
        If Not 声航状态钮.IsDisposed Then 声航状态钮.Dispose()
    End Sub
End Class
