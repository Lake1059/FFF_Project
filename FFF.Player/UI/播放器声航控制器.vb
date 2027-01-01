''' <summary>声航窗口的生命周期控制器。窗口只拿读取器/增益委托，不直接持有播放器会话。</summary>
Friend NotInheritable Class 播放器声航控制器
    Implements IDisposable

    Private ReadOnly 宿主 As Form
    Private ReadOnly 读取器 As 声航场景读取器
    Private ReadOnly 渲染读取器 As 声航渲染读取器
    Private ReadOnly 取句柄 As Func(Of 播放器原生句柄)
    Private 已订阅会话 As 播放器原生句柄
    Private 设备代次 As UInteger?
    Private ReadOnly 本轮借用 As New HashSet(Of 播放器原生句柄)()
    Private 窗口 As Form声航
    Private 已释放 As Boolean
    Friend Property 当前文件 As Func(Of String)
    Friend Property 跳转 As Action(Of Double)
    Friend Property 读取主音量 As Func(Of Single)
    Friend Property 写入主音量 As Func(Of Single, Boolean)

    Friend Sub New(宿主值 As Form, 句柄提供器 As Func(Of 播放器原生句柄))
        ArgumentNullException.ThrowIfNull(宿主值)
        ArgumentNullException.ThrowIfNull(句柄提供器)
        宿主 = 宿主值
        取句柄 = 句柄提供器
        允许测试 = Function() 声航监听.允许测试(取页面指针())
        读取器 = New 声航场景读取器(句柄提供器)
        渲染读取器 = New 声航渲染读取器(句柄提供器)
    End Sub

    Friend ReadOnly Property 可用 As Boolean
        Get
            Return Not 已释放 AndAlso Not 宿主.IsDisposed
        End Get
    End Property

    Friend Property 允许测试 As Func(Of Boolean)
    Friend Property 快速停止测试 As Func(Of Boolean)

    Friend Function 停止测试() As Boolean
        If 窗口 IsNot Nothing AndAlso Not 窗口.IsDisposed Then Return 窗口.停止测试()
        Return 发送停止()
    End Function

    Private Function 发送停止() As Boolean
        If 快速停止测试 IsNot Nothing Then Return 快速停止测试.Invoke()
        ' v2 停止也校验参数；合法占位参数不依赖当前布局。
        Return 渲染读取器.设置扬声器测试(1UI, 1UI, -40.0F, False)
    End Function

    Friend Function 显示() As Boolean
        If Not 可用 Then Return False
        If 窗口 Is Nothing OrElse 窗口.IsDisposed Then
            窗口 = New Form声航(Function() 读取器.读取(),
                Sub(标识, 增益)
                    If Not 读取器.设置增益(标识, 增益) Then 窗口?.报告操作("增益写入失败，请检查当前元素与会话。")
                End Sub,
                New 声航渲染接口 With {
                    .读取配置 = Function() 渲染读取器.读取配置(),
                    .写入配置 = Function(配置) 渲染读取器.写入配置(配置),
                    .读取能力 = Function() 渲染读取器.读取能力(),
                    .读取电平 = Function() 渲染读取器.读取电平(),
                    .重置电平 = Function() 渲染读取器.重置电平(),
                    .读取Iamf = Function() 渲染读取器.读取Iamf(),
                    .设置Iamf归一化 = Function(目标) 渲染读取器.设置Iamf归一化(目标),
                    .读取元素电平 = Function() 渲染读取器.读取元素电平(),
                    .读取元素响度 = Function(标识) 渲染读取器.读取元素响度(标识),
                    .读取Iamf呈现 = Function() 渲染读取器.读取Iamf呈现(),
                    .选择Iamf呈现 = Function(标识) 渲染读取器.选择Iamf呈现(标识),
                    .读取扬声器校准 = Function() 渲染读取器.读取扬声器校准(),
                    .写入扬声器校准 = Function(值) 渲染读取器.写入扬声器校准(值),
                    .重置扬声器校准 = Function() 渲染读取器.重置扬声器校准(),
                    .扬声器测试 = Function(标识, 模式, 电平, 启用)
                                       If Not 启用 Then Return 发送停止()
                                       Return 渲染读取器.设置扬声器测试(标识, 模式, 电平, 启用)
                                   End Function,
                    .读取响度 = Function() 渲染读取器.读取响度(),
                    .重置响度 = Function() 渲染读取器.重置响度(),
                    .设置元素静音 = Function(标识, 静音) 读取器.设置静音(标识, 静音),
                    .设置元素独奏 = Function(标识, 独奏) 读取器.设置独奏(标识, 独奏),
                    .清除元素独奏 = Function() 读取器.清除独奏()
                }, AddressOf 取页面指针, 当前文件, 跳转, 读取主音量, 写入主音量)
            窗口.允许测试 = Function() 允许测试 IsNot Nothing AndAlso 允许测试.Invoke()
            ' 分析页 Dispose 还需借用当前句柄退订；在整个窗口释放后才撤销引用。
            AddHandler 窗口.Disposed, AddressOf 窗口已关闭
        End If
        同步订阅()
        窗口.显示(宿主)
        Return True
    End Function

    ' 页面只能同步读取指针。引用在当前 UI 消息结束即释放，不把播放器寿命延长到关窗。
    Private Function 取页面指针() As IntPtr
        If 已释放 OrElse 窗口 Is Nothing OrElse 窗口.IsDisposed Then Return IntPtr.Zero
        Dim 当前 = 取句柄()
        If 当前 IsNot Nothing AndAlso (当前.IsClosed OrElse 当前.IsInvalid) Then 当前 = Nothing
        If 当前 IsNot 已订阅会话 Then
            结束订阅()
            If Not 窗口.Disposing Then 窗口.会话已更换()
        End If
        If 当前 Is Nothing OrElse Not 宿主.IsHandleCreated OrElse 宿主.Disposing Then Return IntPtr.Zero
        If Not 本轮借用.Contains(当前) Then
            Dim 已加引用 As Boolean
            Try
                当前.DangerousAddRef(已加引用)
                If 本轮借用.Count = 0 Then 宿主.BeginInvoke(New Action(AddressOf 归还页面句柄))
                本轮借用.Add(当前)
            Catch ex As InvalidOperationException
                If 已加引用 Then 当前.DangerousRelease()
                Return IntPtr.Zero
            End Try
        End If
        Dim player = 当前.DangerousGetHandle()
        If 已订阅会话 Is Nothing Then
            已订阅会话 = 当前
            声航监听.订阅(player, True)
        End If
        Return player
    End Function

    Private Sub 归还页面句柄()
        For Each 项 In 本轮借用
            项.DangerousRelease()
        Next
        本轮借用.Clear()
    End Sub

    Friend Sub 同步订阅()
        If 窗口 Is Nothing OrElse 窗口.IsDisposed OrElse 窗口.Disposing Then Return
        Dim player = 取页面指针()
        Dim s As New 声航监听快照
        If Not 声航监听.读取(player, s) Then Return
        If 设备代次.HasValue AndAlso 设备代次.Value <> s.generation Then 窗口.会话已更换()
        设备代次 = s.generation
        If s.subscribed = 0UI Then 声航监听.订阅(player, True)
    End Sub

    Friend Function 元素试听摘要() As String
        Return If(窗口?.元素试听摘要(), String.Empty)
    End Function

    Friend Function 清除元素试听() As Boolean
        Return 窗口 Is Nothing OrElse 窗口.IsDisposed OrElse 窗口.清除元素试听()
    End Function

    Private Sub 结束订阅()
        Dim 旧 = 已订阅会话
        已订阅会话 = Nothing
        设备代次 = Nothing
        If 旧 Is Nothing OrElse 旧.IsClosed OrElse 旧.IsInvalid Then Return
        Dim 已加引用 As Boolean
        Try
            旧.DangerousAddRef(已加引用)
            Dim player = 旧.DangerousGetHandle()
            声航监听.结束按住独听(player)
            Dim s As New 声航监听快照
            If 声航监听.读取(player, s) AndAlso s.可监听 AndAlso
                (s.testing <> 0UI OrElse s.mode <> 0UI OrElse s.dimDb < 0 OrElse s.soloMask <> 0UI OrElse s.muteMask <> 0UI) Then
                声航监听.清除试听(player) ' 保留 CUT、主静音及设备偏好。
            End If
            声航监听.订阅(player, False)
        Catch ex As ObjectDisposedException
            ' 会话已销毁，不向新会话补发旧命令。
        Finally
            If 已加引用 Then 旧.DangerousRelease()
        End Try
    End Sub

    Private Sub 窗口已关闭(sender As Object, e As EventArgs)
        窗口 = Nothing
        结束订阅()
        归还页面句柄()
    End Sub

    Public Sub Dispose() Implements IDisposable.Dispose
        If 已释放 Then Return
        Try
            If 窗口 IsNot Nothing AndAlso Not 窗口.IsDisposed Then 窗口.Dispose()
        Finally
            已释放 = True
            窗口 = Nothing
            结束订阅()
            归还页面句柄()
        End Try
    End Sub
End Class
