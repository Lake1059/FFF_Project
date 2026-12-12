''' <summary>声航窗口的生命周期控制器。窗口只拿读取器/增益委托，不直接持有播放器会话。</summary>
Friend NotInheritable Class 播放器声航控制器
    Implements IDisposable

    Private ReadOnly 宿主 As Form
    Private ReadOnly 读取器 As 声航场景读取器
    Private ReadOnly 渲染读取器 As 声航渲染读取器
    Private 窗口 As Form声航

    Friend Sub New(宿主值 As Form, 句柄提供器 As Func(Of 播放器原生句柄))
        ArgumentNullException.ThrowIfNull(宿主值)
        ArgumentNullException.ThrowIfNull(句柄提供器)
        宿主 = 宿主值
        读取器 = New 声航场景读取器(句柄提供器)
        渲染读取器 = New 声航渲染读取器(句柄提供器)
    End Sub

    Friend ReadOnly Property 可用 As Boolean
        Get
            Return 读取器.可用
        End Get
    End Property

    Friend Function 显示() As Boolean
        If 宿主.IsDisposed Then Return False
        If Not 读取器.可用 Then Return False
        ' Opening an empty stage is worse than saying there is nothing to show.
        If 读取器.读取() Is Nothing Then Return False
        If 窗口 Is Nothing OrElse 窗口.IsDisposed Then
            窗口 = New Form声航(Function() 读取器.读取(),
                Sub(标识, 增益) 读取器.设置增益(标识, 增益),
                New 声航渲染接口 With {
                    .读取配置 = Function() 渲染读取器.读取配置(),
                    .写入配置 = Function(配置) 渲染读取器.写入配置(配置),
                    .读取能力 = Function() 渲染读取器.读取能力(),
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
                                       Return 渲染读取器.设置扬声器测试(标识, 模式, 电平, 启用)
                                   End Function,
                    .读取响度 = Function() 渲染读取器.读取响度(),
                    .重置响度 = Function() 渲染读取器.重置响度(),
                    .设置元素静音 = Function(标识, 静音) 读取器.设置静音(标识, 静音),
                    .设置元素独奏 = Function(标识, 独奏) 读取器.设置独奏(标识, 独奏),
                    .清除元素独奏 = Function() 读取器.清除独奏()
                })
            AddHandler 窗口.FormClosed, Sub() 窗口 = Nothing
        End If
        窗口.显示(宿主)
        Return True
    End Function

    Public Sub Dispose() Implements IDisposable.Dispose
        If 窗口 IsNot Nothing AndAlso Not 窗口.IsDisposed Then 窗口.Dispose()
        窗口 = Nothing
    End Sub
End Class
