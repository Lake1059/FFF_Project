Imports System.Runtime.InteropServices

''' <summary>统一空间引擎的可调渲染参数（低音管理 / 峰值限幅 / 双耳 HRTF）。
''' 默认值与内核 SpatialRenderConfig 的默认值一致，未播放时也能先调好。</summary>
Friend NotInheritable Class 声航渲染配置
    Public 主增益Db As Single
    Public 头宽缩放 As Single = 1.0F
    Public 耳高 As Single
    Public 双耳时差缩放 As Single = 1.0F
    Public 亮度Db As Single
    Public 交叉馈送 As Single
    Public 低音管理 As Boolean
    Public 低音分频Hz As Single = 80.0F
    Public 低音增益Db As Single
    Public 限幅 As Boolean
    Public 限幅阈值Db As Single = -1.0F
    Public 限幅释放Ms As Single = 120.0F

    Friend Function 复制() As 声航渲染配置
        Return New 声航渲染配置 With {
            .主增益Db = 主增益Db,
            .头宽缩放 = 头宽缩放,
            .耳高 = 耳高,
            .双耳时差缩放 = 双耳时差缩放,
            .亮度Db = 亮度Db,
            .交叉馈送 = 交叉馈送,
            .低音管理 = 低音管理,
            .低音分频Hz = 低音分频Hz,
            .低音增益Db = 低音增益Db,
            .限幅 = 限幅,
            .限幅阈值Db = 限幅阈值Db,
            .限幅释放Ms = 限幅释放Ms
        }
    End Function

    ''' <summary>用于 300 ms 回读时避免把用户正在拖的滑块拽回去。</summary>
    Friend Function 近似等于(其他 As 声航渲染配置) As Boolean
        If 其他 Is Nothing Then Return False
        Return 近似(主增益Db, 其他.主增益Db) AndAlso 近似(头宽缩放, 其他.头宽缩放) AndAlso
            近似(耳高, 其他.耳高) AndAlso 近似(双耳时差缩放, 其他.双耳时差缩放) AndAlso
            近似(亮度Db, 其他.亮度Db) AndAlso 近似(交叉馈送, 其他.交叉馈送) AndAlso
            低音管理 = 其他.低音管理 AndAlso 近似(低音分频Hz, 其他.低音分频Hz) AndAlso
            近似(低音增益Db, 其他.低音增益Db) AndAlso 限幅 = 其他.限幅 AndAlso
            近似(限幅阈值Db, 其他.限幅阈值Db) AndAlso 近似(限幅释放Ms, 其他.限幅释放Ms)
    End Function

    Private Shared Function 近似(左 As Single, 右 As Single) As Boolean
        Return Math.Abs(左 - 右) <= 0.01F
    End Function
End Class

''' <summary>当前端点与引擎实际能做的渲染项。False 的项必须在界面上禁用。</summary>
Friend NotInheritable Class 声航渲染能力
    Public 可用 As Boolean
    Public 耳机 As Boolean
    Public 低音管理 As Boolean
    Public 限幅 As Boolean
    Public HRTF As Boolean
    Public HRTF个性化 As Boolean
    Public 头部追踪 As Boolean
    Public 房间校正 As Boolean
    Public 响度 As Boolean
End Class

''' <summary>窗口拿到的渲染回调集合；测试可注入假的实现，不依赖原生会话。</summary>
Friend NotInheritable Class 声航渲染接口
    Public 读取配置 As Func(Of 声航渲染配置)
    Public 写入配置 As Func(Of 声航渲染配置, Boolean)
    Public 读取能力 As Func(Of 声航渲染能力)
End Class

''' <summary>把 FFF3FP_Get/SetSpatialRenderConfig 与能力读取包成托管模型。
''' 旧内核没有这些导出时 可用 = False，窗口整页禁用而不是崩溃。</summary>
Friend NotInheritable Class 声航渲染读取器
    Private Const 配置字节数 As Integer = 56
    Private Const 能力字节数 As Integer = 40
    Private Const 渲染接口版本 As UInteger = 1UI

    Private ReadOnly 句柄提供器 As Func(Of 播放器原生句柄)

    Friend Sub New(句柄提供器值 As Func(Of 播放器原生句柄))
        ArgumentNullException.ThrowIfNull(句柄提供器值)
        句柄提供器 = 句柄提供器值
    End Sub

    Friend ReadOnly Property 可用 As Boolean
        Get
            Return 播放器原生接口.支持空间渲染配置
        End Get
    End Property

    ''' <summary>没有会话、旧内核、调用失败都返回 Nothing。</summary>
    Friend Function 读取配置() As 声航渲染配置
        If Not 可用 Then Return Nothing
        Dim 句柄 = 句柄提供器()
        If 句柄 Is Nothing OrElse 句柄.IsInvalid OrElse 句柄.IsClosed Then Return Nothing

        Dim 已加引用 As Boolean = False
        Dim 缓冲区 As IntPtr = IntPtr.Zero
        Try
            句柄.DangerousAddRef(已加引用)
            缓冲区 = Marshal.AllocHGlobal(配置字节数)
            Marshal.WriteInt32(缓冲区, 0, 配置字节数)
            Marshal.WriteInt32(缓冲区, 4, CInt(渲染接口版本))
            If 播放器原生接口.读取空间渲染配置(句柄.DangerousGetHandle(), 缓冲区) <> 原生播放器结果.成功 Then
                Return Nothing
            End If
            If Marshal.ReadInt32(缓冲区, 0) < 配置字节数 Then Return Nothing
            Dim 原生 = Marshal.PtrToStructure(Of 原生空间渲染配置)(缓冲区)
            Return New 声航渲染配置 With {
                .主增益Db = 原生.主增益Db,
                .头宽缩放 = 原生.头宽缩放,
                .耳高 = 原生.耳高,
                .双耳时差缩放 = 原生.双耳时差缩放,
                .亮度Db = 原生.亮度Db,
                .交叉馈送 = 原生.交叉馈送,
                .低音管理 = 原生.低音管理 <> 0UI,
                .低音分频Hz = 原生.低音分频Hz,
                .低音增益Db = 原生.低音增益Db,
                .限幅 = 原生.限幅器 <> 0UI,
                .限幅阈值Db = 原生.限幅阈值Db,
                .限幅释放Ms = 原生.限幅释放Ms
            }
        Catch ex As ObjectDisposedException
            Return Nothing
        Catch ex As Exception
            Return Nothing
        Finally
            If 缓冲区 <> IntPtr.Zero Then Marshal.FreeHGlobal(缓冲区)
            If 已加引用 Then 句柄.DangerousRelease()
        End Try
    End Function

    Friend Function 写入配置(值 As 声航渲染配置) As Boolean
        If Not 可用 OrElse 值 Is Nothing Then Return False
        Dim 句柄 = 句柄提供器()
        If 句柄 Is Nothing OrElse 句柄.IsInvalid OrElse 句柄.IsClosed Then Return False

        Dim 已加引用 As Boolean = False
        Dim 缓冲区 As IntPtr = IntPtr.Zero
        Try
            句柄.DangerousAddRef(已加引用)
            Dim 原生 As New 原生空间渲染配置 With {
                .大小 = 配置字节数,
                .版本 = 渲染接口版本,
                .主增益Db = 值.主增益Db,
                .头宽缩放 = 值.头宽缩放,
                .耳高 = 值.耳高,
                .双耳时差缩放 = 值.双耳时差缩放,
                .亮度Db = 值.亮度Db,
                .交叉馈送 = 值.交叉馈送,
                .低音管理 = If(值.低音管理, 1UI, 0UI),
                .低音分频Hz = 值.低音分频Hz,
                .低音增益Db = 值.低音增益Db,
                .限幅器 = If(值.限幅, 1UI, 0UI),
                .限幅阈值Db = 值.限幅阈值Db,
                .限幅释放Ms = 值.限幅释放Ms
            }
            缓冲区 = Marshal.AllocHGlobal(配置字节数)
            Marshal.StructureToPtr(原生, 缓冲区, False)
            Return 播放器原生接口.写入空间渲染配置(
                句柄.DangerousGetHandle(), 缓冲区) = 原生播放器结果.成功
        Catch ex As ObjectDisposedException
            Return False
        Catch ex As Exception
            Return False
        Finally
            If 缓冲区 <> IntPtr.Zero Then Marshal.FreeHGlobal(缓冲区)
            If 已加引用 Then 句柄.DangerousRelease()
        End Try
    End Function

    Friend Function 读取能力() As 声航渲染能力
        If Not 可用 Then Return Nothing
        Dim 句柄 = 句柄提供器()
        If 句柄 Is Nothing OrElse 句柄.IsInvalid OrElse 句柄.IsClosed Then Return Nothing

        Dim 已加引用 As Boolean = False
        Dim 缓冲区 As IntPtr = IntPtr.Zero
        Try
            句柄.DangerousAddRef(已加引用)
            缓冲区 = Marshal.AllocHGlobal(能力字节数)
            Marshal.WriteInt32(缓冲区, 0, 能力字节数)
            Marshal.WriteInt32(缓冲区, 4, CInt(渲染接口版本))
            If 播放器原生接口.读取空间渲染能力(句柄.DangerousGetHandle(), 缓冲区) <> 原生播放器结果.成功 Then
                Return Nothing
            End If
            If Marshal.ReadInt32(缓冲区, 0) < 能力字节数 Then Return Nothing
            Dim 原生 = Marshal.PtrToStructure(Of 原生空间渲染能力)(缓冲区)
            Return New 声航渲染能力 With {
                .可用 = True,
                .耳机 = 原生.耳机 <> 0UI,
                .低音管理 = 原生.低音管理 <> 0UI,
                .限幅 = 原生.限幅器 <> 0UI,
                .HRTF = 原生.HRTF <> 0UI,
                .HRTF个性化 = 原生.HRTF个性化 <> 0UI,
                .头部追踪 = 原生.头部追踪 <> 0UI,
                .房间校正 = 原生.房间校正 <> 0UI,
                .响度 = 原生.响度 <> 0UI
            }
        Catch ex As ObjectDisposedException
            Return Nothing
        Catch ex As Exception
            Return Nothing
        Finally
            If 缓冲区 <> IntPtr.Zero Then Marshal.FreeHGlobal(缓冲区)
            If 已加引用 Then 句柄.DangerousRelease()
        End Try
    End Function
End Class
