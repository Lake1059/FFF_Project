Imports System.Runtime.InteropServices

''' <summary>声床路由策略；数值与 C 侧 FFFPlayer::Spatial::BedPolicy 一致。</summary>
Friend Enum 声航声床策略 As UInteger
    自动 = 0
    直通 = 1
    下混 = 2
    上混 = 3
    双耳化 = 4
    关闭 = 5
End Enum

''' <summary>统一空间引擎的可调渲染/监听参数。
''' 默认值与内核 SpatialRenderConfig 的默认值一致，未播放时也能先调好。</summary>
Friend NotInheritable Class 声航渲染配置
    Public 主增益Db As Single
    Public 声床策略 As 声航声床策略 = 声航声床策略.自动
    Public HOA最大阶数 As UInteger = 2UI
    Public 单声道检查 As Boolean
    Public 对象宽度缩放 As Single = 1.0F
    Public 对象扩散缩放 As Single = 1.0F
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
            .声床策略 = 声床策略,
            .HOA最大阶数 = HOA最大阶数,
            .单声道检查 = 单声道检查,
            .对象宽度缩放 = 对象宽度缩放,
            .对象扩散缩放 = 对象扩散缩放,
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

    ''' <summary>把导入 JSON 或旧配置钳制到内核接受的范围内。</summary>
    Friend Function 已规范化() As 声航渲染配置
        Dim 值 = 复制()
        值.主增益Db = Math.Clamp(值.主增益Db, -96.0F, 24.0F)
        值.HOA最大阶数 = Math.Min(值.HOA最大阶数, 2UI)
        值.对象宽度缩放 = Math.Clamp(值.对象宽度缩放, 0.0F, 2.0F)
        值.对象扩散缩放 = Math.Clamp(值.对象扩散缩放, 0.0F, 2.0F)
        值.头宽缩放 = Math.Clamp(值.头宽缩放, 0.5F, 2.0F)
        值.耳高 = Math.Clamp(值.耳高, -1.0F, 1.0F)
        值.双耳时差缩放 = Math.Clamp(值.双耳时差缩放, 0.5F, 2.0F)
        值.亮度Db = Math.Clamp(值.亮度Db, -24.0F, 24.0F)
        值.交叉馈送 = Math.Clamp(值.交叉馈送, 0.0F, 0.5F)
        值.低音分频Hz = Math.Clamp(值.低音分频Hz, 20.0F, 400.0F)
        值.低音增益Db = Math.Clamp(值.低音增益Db, -24.0F, 24.0F)
        值.限幅阈值Db = Math.Clamp(值.限幅阈值Db, -60.0F, 0.0F)
        值.限幅释放Ms = Math.Clamp(值.限幅释放Ms, 1.0F, 1000.0F)
        If 值.声床策略 > 声航声床策略.关闭 Then 值.声床策略 = 声航声床策略.自动
        Return 值
    End Function

    ''' <summary>用于 300 ms 回读时避免把用户正在拖的滑块拽回去。</summary>
    Friend Function 近似等于(其他 As 声航渲染配置) As Boolean
        If 其他 Is Nothing Then Return False
        Return 近似(主增益Db, 其他.主增益Db) AndAlso 声床策略 = 其他.声床策略 AndAlso
            HOA最大阶数 = 其他.HOA最大阶数 AndAlso 单声道检查 = 其他.单声道检查 AndAlso
            近似(对象宽度缩放, 其他.对象宽度缩放) AndAlso
            近似(对象扩散缩放, 其他.对象扩散缩放) AndAlso
            近似(头宽缩放, 其他.头宽缩放) AndAlso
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
    Public 声床策略 As Boolean
    Public HOA As Boolean
    Public 对象宽度 As Boolean
    Public 对象扩散 As Boolean
    Public 电平表 As Boolean
    Public 单声道检查 As Boolean
    Public 输出声道数 As UInteger
    Public 渲染声道数 As UInteger
    Public 采样率 As UInteger
End Class

''' <summary>内核最后一帧的真实电平；不是 UI 动画。</summary>
Friend NotInheritable Class 声航渲染电平
    Public 可用 As Boolean
    Public 声道数 As UInteger
    Public 削波计数 As UInteger
    Public 输入峰值 As Single
    Public 输出峰值 As Single
    Public 输出Rms As Single
    Public 限幅衰减Db As Single
    Public LFE峰值 As Single
    Public ReadOnly 声道峰值 As New List(Of Single)()

    Friend Function 复制() As 声航渲染电平
        Dim 值 As New 声航渲染电平 With {
            .可用 = 可用, .声道数 = 声道数, .削波计数 = 削波计数,
            .输入峰值 = 输入峰值, .输出峰值 = 输出峰值, .输出Rms = 输出Rms,
            .限幅衰减Db = 限幅衰减Db, .LFE峰值 = LFE峰值
        }
        值.声道峰值.AddRange(声道峰值)
        Return 值
    End Function
End Class

''' <summary>IAMF 流声明的事实。已声明响度 = False 时数值无效，界面必须写“未声明”，
''' 不能把 0 LUFS 当成测量值显示。</summary>
Friend NotInheritable Class 声航Iamf信息
    Public 可用 As Boolean
    Public 激活 As Boolean
    Public 呈现Id As UInteger
    Public 内容声道数 As UInteger
    Public 已声明响度 As Boolean
    Public 有真峰值 As Boolean
    Public 综合响度Lkfs As Single
    Public 数字峰值Dbfs As Single
    Public 真峰值Dbtp As Single
    Public 响度范围Lu As UInteger
    Public 归一化目标Lkfs As Single
    Public 归一化增量Db As Single
End Class

''' <summary>逐元素监听事实：推子后、求和前的真实峰值/RMS 与 M/S 状态。</summary>
Friend NotInheritable Class 声航元素电平
    Public 标识 As UInteger
    Public 类型 As UInteger
    Public 声道数 As UInteger
    Public 静音 As Boolean
    Public 独奏 As Boolean
    Public 增量Db As Single
    Public 峰值 As Single
    Public Rms As Single
End Class

''' <summary>BS.1770 节目响度与真峰值；有效 = False 时界面只能显示“—”。</summary>
Friend NotInheritable Class 声航响度电平
    Public 可用 As Boolean
    Public 有效 As Boolean
    Public 声道数 As UInteger
    Public 块数 As UInteger
    Public 瞬时Lufs As Single
    Public 短时Lufs As Single
    Public 综合Lufs As Single
    Public 响度范围Lu As Single
    Public 真峰值Dbtp As Single
    Public 最大真峰值Dbtp As Single
    Public 样本峰值Dbfs As Single
End Class

''' <summary>逐元素 BS.1770 读数；有效 = False 时界面只能显示“—”。</summary>
Friend NotInheritable Class 声航元素响度
    Public 可用 As Boolean
    Public 有效 As Boolean
    Public 声道数 As UInteger
    Public 块数 As UInteger
    Public 瞬时Lufs As Single
    Public 综合Lufs As Single
    Public 真峰值Dbtp As Single
End Class

''' <summary>IAMF Mix Presentation 列表项。</summary>
Friend NotInheritable Class 声航Iamf呈现
    Public 标识 As UInteger
    Public 元素数 As UInteger
    Public 当前 As Boolean
End Class

''' <summary>逐扬声器监听校准；标识对应引擎的 SpeakerId。</summary>
Friend NotInheritable Class 声航扬声器校准
    Public 标识 As UInteger
    Public 启用 As Boolean
    Public 微调Db As Single
    Public 延迟Ms As Single
    Public 低音送出 As Boolean
    Public 低音送出Db As Single
End Class

''' <summary>窗口拿到的渲染回调集合；测试可注入假的实现，不依赖原生会话。</summary>
Friend NotInheritable Class 声航渲染接口
    Public 读取配置 As Func(Of 声航渲染配置)
    Public 写入配置 As Func(Of 声航渲染配置, Boolean)
    Public 读取能力 As Func(Of 声航渲染能力)
    Public 读取电平 As Func(Of 声航渲染电平)
    Public 重置电平 As Func(Of Boolean)
    Public 读取Iamf As Func(Of 声航Iamf信息)
    Public 设置Iamf归一化 As Func(Of Single, Boolean)
    Public 读取元素电平 As Func(Of IReadOnlyList(Of 声航元素电平))
    Public 读取元素响度 As Func(Of UInteger, 声航元素响度)
    Public 读取Iamf呈现 As Func(Of IReadOnlyList(Of 声航Iamf呈现))
    Public 选择Iamf呈现 As Func(Of UInteger, Boolean)
    Public 读取扬声器校准 As Func(Of IReadOnlyList(Of 声航扬声器校准))
    Public 写入扬声器校准 As Func(Of 声航扬声器校准, Boolean)
    Public 重置扬声器校准 As Func(Of Boolean)
    Public 扬声器测试 As Func(Of UInteger, UInteger, Single, Boolean, Boolean)
    Public 读取响度 As Func(Of 声航响度电平)
    Public 重置响度 As Func(Of Boolean)
    Public 设置元素静音 As Func(Of UInteger, Boolean, Boolean)
    Public 设置元素独奏 As Func(Of UInteger, Boolean, Boolean)
    Public 清除元素独奏 As Func(Of Boolean)
End Class

''' <summary>把 FFF3FP_Get/SetSpatialRenderConfig、Capabilities 与 Meter 包成托管模型。
''' 旧内核没有这些导出时 可用 = False，窗口整页禁用而不是崩溃。</summary>
Friend NotInheritable Class 声航渲染读取器
    Private Const 配置字节数 As Integer = 80
    Private Const 能力字节数 As Integer = 80
    Private Const 电平字节数 As Integer = 132
    Private Const Iamf字节数 As Integer = 56
    Private Const 元素电平字节数 As Integer = 44
    Private Const 元素响度字节数 As Integer = 40
    Private Const Iamf呈现字节数 As Integer = 32
    Private Const 扬声器校准字节数 As Integer = 36
    Private Const 响度电平字节数 As Integer = 52
    Private Const 渲染接口版本 As UInteger = 2UI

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

    Friend ReadOnly Property 电平可用 As Boolean
        Get
            Return 播放器原生接口.支持空间渲染电平
        End Get
    End Property

    Friend ReadOnly Property Iamf可用 As Boolean
        Get
            Return 播放器原生接口.支持空间Iamf信息
        End Get
    End Property

    Friend ReadOnly Property 元素电平可用 As Boolean
        Get
            Return 播放器原生接口.支持空间元素监听
        End Get
    End Property

    Friend ReadOnly Property 响度可用 As Boolean
        Get
            Return 播放器原生接口.支持空间响度电平
        End Get
    End Property

    Friend ReadOnly Property 元素响度可用 As Boolean
        Get
            Return 播放器原生接口.支持空间元素响度
        End Get
    End Property

    Friend ReadOnly Property Iamf呈现可用 As Boolean
        Get
            Return 播放器原生接口.支持空间Iamf呈现
        End Get
    End Property

    Friend ReadOnly Property 扬声器校准可用 As Boolean
        Get
            Return 播放器原生接口.支持扬声器校准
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
                .声床策略 = CType(原生.声床策略, 声航声床策略),
                .HOA最大阶数 = 原生.HOA最大阶数,
                .单声道检查 = 原生.单声道检查 <> 0UI,
                .对象宽度缩放 = 原生.对象宽度缩放,
                .对象扩散缩放 = 原生.对象扩散缩放,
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
            }.已规范化()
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
            Dim 规范 = 值.已规范化()
            Dim 原生 As New 原生空间渲染配置 With {
                .大小 = 配置字节数,
                .版本 = 渲染接口版本,
                .主增益Db = 规范.主增益Db,
                .声床策略 = CUInt(规范.声床策略),
                .HOA最大阶数 = 规范.HOA最大阶数,
                .单声道检查 = If(规范.单声道检查, 1UI, 0UI),
                .对象宽度缩放 = 规范.对象宽度缩放,
                .对象扩散缩放 = 规范.对象扩散缩放,
                .头宽缩放 = 规范.头宽缩放,
                .耳高 = 规范.耳高,
                .双耳时差缩放 = 规范.双耳时差缩放,
                .亮度Db = 规范.亮度Db,
                .交叉馈送 = 规范.交叉馈送,
                .低音管理 = If(规范.低音管理, 1UI, 0UI),
                .低音分频Hz = 规范.低音分频Hz,
                .低音增益Db = 规范.低音增益Db,
                .限幅器 = If(规范.限幅, 1UI, 0UI),
                .限幅阈值Db = 规范.限幅阈值Db,
                .限幅释放Ms = 规范.限幅释放Ms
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
                .响度 = 原生.响度 <> 0UI,
                .声床策略 = 原生.声床策略 <> 0UI,
                .HOA = 原生.HOA <> 0UI,
                .对象宽度 = 原生.对象宽度 <> 0UI,
                .对象扩散 = 原生.对象扩散 <> 0UI,
                .电平表 = 原生.电平表 <> 0UI,
                .单声道检查 = 原生.单声道检查 <> 0UI,
                .输出声道数 = 原生.输出声道数,
                .渲染声道数 = 原生.渲染声道数,
                .采样率 = 原生.采样率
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

    Friend Function 读取电平() As 声航渲染电平
        If Not 电平可用 Then Return Nothing
        Dim 句柄 = 句柄提供器()
        If 句柄 Is Nothing OrElse 句柄.IsInvalid OrElse 句柄.IsClosed Then Return Nothing

        Dim 已加引用 As Boolean = False
        Dim 缓冲区 As IntPtr = IntPtr.Zero
        Try
            句柄.DangerousAddRef(已加引用)
            缓冲区 = Marshal.AllocHGlobal(电平字节数)
            Marshal.WriteInt32(缓冲区, 0, 电平字节数)
            Marshal.WriteInt32(缓冲区, 4, CInt(渲染接口版本))
            If 播放器原生接口.读取空间渲染电平(句柄.DangerousGetHandle(), 缓冲区) <> 原生播放器结果.成功 Then
                Return Nothing
            End If
            If Marshal.ReadInt32(缓冲区, 0) < 电平字节数 Then Return Nothing
            Dim 原生 = Marshal.PtrToStructure(Of 原生空间渲染电平)(缓冲区)
            Dim 值 As New 声航渲染电平 With {
                .可用 = True,
                .声道数 = Math.Min(原生.声道数, 24UI),
                .削波计数 = 原生.削波计数,
                .输入峰值 = 原生.输入峰值,
                .输出峰值 = 原生.输出峰值,
                .输出Rms = 原生.输出Rms,
                .限幅衰减Db = 原生.限幅衰减Db,
                .LFE峰值 = 原生.LFE峰值
            }
            If 原生.声道峰值 IsNot Nothing Then
                For 索引 = 0 To Math.Min(CInt(值.声道数), 原生.声道峰值.Length) - 1
                    值.声道峰值.Add(原生.声道峰值(索引))
                Next
            End If
            Return 值
        Catch ex As ObjectDisposedException
            Return Nothing
        Catch ex As Exception
            Return Nothing
        Finally
            If 缓冲区 <> IntPtr.Zero Then Marshal.FreeHGlobal(缓冲区)
            If 已加引用 Then 句柄.DangerousRelease()
        End Try
    End Function

    Friend Function 重置电平() As Boolean
        If Not 电平可用 Then Return False
        Dim 句柄 = 句柄提供器()
        If 句柄 Is Nothing OrElse 句柄.IsInvalid OrElse 句柄.IsClosed Then Return False
        Dim 已加引用 As Boolean = False
        Try
            句柄.DangerousAddRef(已加引用)
            Return 播放器原生接口.重置空间渲染电平(
                句柄.DangerousGetHandle()) = 原生播放器结果.成功
        Catch ex As ObjectDisposedException
            Return False
        Catch ex As Exception
            Return False
        Finally
            If 已加引用 Then 句柄.DangerousRelease()
        End Try
    End Function

    ''' <summary>没有 IAMF 音轨或旧内核时返回 Nothing；激活但流未声明响度时
    ''' 返回 已声明响度 = False，由界面决定怎么标注。</summary>
    Friend Function 读取Iamf() As 声航Iamf信息
        If Not Iamf可用 Then Return Nothing
        Dim 句柄 = 句柄提供器()
        If 句柄 Is Nothing OrElse 句柄.IsInvalid OrElse 句柄.IsClosed Then Return Nothing

        Dim 已加引用 As Boolean = False
        Dim 缓冲区 As IntPtr = IntPtr.Zero
        Try
            句柄.DangerousAddRef(已加引用)
            缓冲区 = Marshal.AllocHGlobal(Iamf字节数)
            Marshal.WriteInt32(缓冲区, 0, Iamf字节数)
            Marshal.WriteInt32(缓冲区, 4, CInt(渲染接口版本))
            If 播放器原生接口.读取空间Iamf信息(句柄.DangerousGetHandle(), 缓冲区) <> 原生播放器结果.成功 Then
                Return Nothing
            End If
            If Marshal.ReadInt32(缓冲区, 0) < Iamf字节数 Then Return Nothing
            Dim 原生 = Marshal.PtrToStructure(Of 原生空间Iamf信息)(缓冲区)
            Return New 声航Iamf信息 With {
                .可用 = True,
                .激活 = 原生.激活 <> 0UI,
                .呈现Id = 原生.呈现Id,
                .内容声道数 = 原生.内容声道数,
                .已声明响度 = 原生.已声明响度 <> 0UI,
                .有真峰值 = 原生.有真峰值 <> 0UI,
                .综合响度Lkfs = 原生.综合响度Lkfs,
                .数字峰值Dbfs = 原生.数字峰值Dbfs,
                .真峰值Dbtp = 原生.真峰值Dbtp,
                .响度范围Lu = 原生.响度范围Lu,
                .归一化目标Lkfs = 原生.归一化目标Lkfs,
                .归一化增量Db = 原生.归一化增量Db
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

    Friend Function 读取元素电平() As IReadOnlyList(Of 声航元素电平)
        If Not 元素电平可用 Then Return Nothing
        Dim 句柄 = 句柄提供器()
        If 句柄 Is Nothing OrElse 句柄.IsInvalid OrElse 句柄.IsClosed Then Return Nothing

        Dim 已加引用 As Boolean = False
        Dim 列表 As New List(Of 声航元素电平)()
        Try
            句柄.DangerousAddRef(已加引用)
            Dim 数量 As UInteger = 0
            If 播放器原生接口.读取空间元素电平数量(句柄.DangerousGetHandle(), 数量) <> 原生播放器结果.成功 Then
                Return Nothing
            End If
            数量 = Math.Min(数量, 64UI)
            If 数量 = 0UI Then Return 列表
            For 索引 = 0UI To 数量 - 1UI
                Dim 缓冲区 = Marshal.AllocHGlobal(元素电平字节数)
                Try
                    Marshal.WriteInt32(缓冲区, 0, 元素电平字节数)
                    Marshal.WriteInt32(缓冲区, 4, CInt(渲染接口版本))
                    If 播放器原生接口.读取空间元素电平(
                        句柄.DangerousGetHandle(), 索引, 缓冲区) <> 原生播放器结果.成功 Then Continue For
                    If Marshal.ReadInt32(缓冲区, 0) < 元素电平字节数 Then Continue For
                    Dim 原生 = Marshal.PtrToStructure(Of 原生空间元素电平)(缓冲区)
                    列表.Add(New 声航元素电平 With {
                        .标识 = 原生.标识,
                        .类型 = 原生.类型,
                        .声道数 = 原生.声道数,
                        .静音 = 原生.静音 <> 0UI,
                        .独奏 = 原生.独奏 <> 0UI,
                        .增量Db = 原生.增量Db,
                        .峰值 = 原生.峰值,
                        .Rms = 原生.Rms
                    })
                Finally
                    Marshal.FreeHGlobal(缓冲区)
                End Try
            Next
            Return 列表
        Catch ex As ObjectDisposedException
            Return Nothing
        Catch ex As Exception
            Return Nothing
        Finally
            If 已加引用 Then 句柄.DangerousRelease()
        End Try
    End Function

    Friend Function 读取响度() As 声航响度电平
        If Not 响度可用 Then Return Nothing
        Dim 句柄 = 句柄提供器()
        If 句柄 Is Nothing OrElse 句柄.IsInvalid OrElse 句柄.IsClosed Then Return Nothing

        Dim 已加引用 As Boolean = False
        Dim 缓冲区 As IntPtr = IntPtr.Zero
        Try
            句柄.DangerousAddRef(已加引用)
            缓冲区 = Marshal.AllocHGlobal(响度电平字节数)
            Marshal.WriteInt32(缓冲区, 0, 响度电平字节数)
            Marshal.WriteInt32(缓冲区, 4, CInt(渲染接口版本))
            If 播放器原生接口.读取空间响度电平(句柄.DangerousGetHandle(), 缓冲区) <> 原生播放器结果.成功 Then
                Return Nothing
            End If
            If Marshal.ReadInt32(缓冲区, 0) < 响度电平字节数 Then Return Nothing
            Dim 原生 = Marshal.PtrToStructure(Of 原生空间响度电平)(缓冲区)
            Return New 声航响度电平 With {
                .可用 = True,
                .有效 = 原生.有效 <> 0UI,
                .声道数 = 原生.声道数,
                .块数 = 原生.块数,
                .瞬时Lufs = 原生.瞬时Lufs,
                .短时Lufs = 原生.短时Lufs,
                .综合Lufs = 原生.综合Lufs,
                .响度范围Lu = 原生.响度范围Lu,
                .真峰值Dbtp = 原生.真峰值Dbtp,
                .最大真峰值Dbtp = 原生.最大真峰值Dbtp,
                .样本峰值Dbfs = 原生.样本峰值Dbfs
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

    Friend Function 重置响度() As Boolean
        If Not 响度可用 Then Return False
        Dim 句柄 = 句柄提供器()
        If 句柄 Is Nothing OrElse 句柄.IsInvalid OrElse 句柄.IsClosed Then Return False
        Dim 已加引用 As Boolean = False
        Try
            句柄.DangerousAddRef(已加引用)
            Return 播放器原生接口.重置空间响度电平(
                句柄.DangerousGetHandle()) = 原生播放器结果.成功
        Catch ex As ObjectDisposedException
            Return False
        Catch ex As Exception
            Return False
        Finally
            If 已加引用 Then 句柄.DangerousRelease()
        End Try
    End Function

    Friend Function 读取元素响度(标识 As UInteger) As 声航元素响度
        If Not 元素响度可用 Then Return Nothing
        Dim 句柄 = 句柄提供器()
        If 句柄 Is Nothing OrElse 句柄.IsInvalid OrElse 句柄.IsClosed Then Return Nothing
        Dim 已加引用 As Boolean = False
        Dim 缓冲区 As IntPtr = IntPtr.Zero
        Try
            句柄.DangerousAddRef(已加引用)
            缓冲区 = Marshal.AllocHGlobal(元素响度字节数)
            Marshal.WriteInt32(缓冲区, 0, 元素响度字节数)
            Marshal.WriteInt32(缓冲区, 4, CInt(渲染接口版本))
            If 播放器原生接口.读取空间元素响度(
                句柄.DangerousGetHandle(), 标识, 缓冲区) <> 原生播放器结果.成功 Then Return Nothing
            If Marshal.ReadInt32(缓冲区, 0) < 元素响度字节数 Then Return Nothing
            Dim 原生 = Marshal.PtrToStructure(Of 原生空间元素响度)(缓冲区)
            Return New 声航元素响度 With {
                .可用 = True,
                .有效 = 原生.有效 <> 0UI,
                .声道数 = 原生.声道数,
                .块数 = 原生.块数,
                .瞬时Lufs = 原生.瞬时Lufs,
                .综合Lufs = 原生.综合Lufs,
                .真峰值Dbtp = 原生.真峰值Dbtp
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

    Friend Function 读取Iamf呈现() As IReadOnlyList(Of 声航Iamf呈现)
        If Not Iamf呈现可用 Then Return Nothing
        Dim 句柄 = 句柄提供器()
        If 句柄 Is Nothing OrElse 句柄.IsInvalid OrElse 句柄.IsClosed Then Return Nothing
        Dim 已加引用 As Boolean = False
        Try
            句柄.DangerousAddRef(已加引用)
            Dim 数量 As UInteger = 0
            If 播放器原生接口.读取空间Iamf呈现数量(
                句柄.DangerousGetHandle(), 数量) <> 原生播放器结果.成功 Then Return Nothing
            数量 = Math.Min(数量, 32UI)
            Dim 列表 As New List(Of 声航Iamf呈现)(CInt(数量))
            For 索引 = 0UI To 数量 - 1UI
                Dim 缓冲区 = Marshal.AllocHGlobal(Iamf呈现字节数)
                Try
                    Marshal.WriteInt32(缓冲区, 0, Iamf呈现字节数)
                    Marshal.WriteInt32(缓冲区, 4, CInt(渲染接口版本))
                    If 播放器原生接口.读取空间Iamf呈现(
                        句柄.DangerousGetHandle(), 索引, 缓冲区) <> 原生播放器结果.成功 Then Continue For
                    If Marshal.ReadInt32(缓冲区, 0) < Iamf呈现字节数 Then Continue For
                    Dim 原生 = Marshal.PtrToStructure(Of 原生Iamf呈现)(缓冲区)
                    列表.Add(New 声航Iamf呈现 With {
                        .标识 = 原生.标识,
                        .元素数 = 原生.元素数,
                        .当前 = 原生.当前 <> 0UI
                    })
                Finally
                    Marshal.FreeHGlobal(缓冲区)
                End Try
            Next
            Return 列表
        Catch ex As ObjectDisposedException
            Return Nothing
        Catch ex As Exception
            Return Nothing
        Finally
            If 已加引用 Then 句柄.DangerousRelease()
        End Try
    End Function

    Friend Function 选择Iamf呈现(标识 As UInteger) As Boolean
        If Not Iamf呈现可用 Then Return False
        Dim 句柄 = 句柄提供器()
        If 句柄 Is Nothing OrElse 句柄.IsInvalid OrElse 句柄.IsClosed Then Return False
        Dim 已加引用 As Boolean = False
        Try
            句柄.DangerousAddRef(已加引用)
            Return 播放器原生接口.选择空间Iamf呈现(
                句柄.DangerousGetHandle(), 标识) = 原生播放器结果.成功
        Catch ex As ObjectDisposedException
            Return False
        Catch ex As Exception
            Return False
        Finally
            If 已加引用 Then 句柄.DangerousRelease()
        End Try
    End Function

    Friend Function 读取扬声器校准() As IReadOnlyList(Of 声航扬声器校准)
        If Not 扬声器校准可用 Then Return Nothing
        Dim 句柄 = 句柄提供器()
        If 句柄 Is Nothing OrElse 句柄.IsInvalid OrElse 句柄.IsClosed Then Return Nothing
        Dim 已加引用 As Boolean = False
        Try
            句柄.DangerousAddRef(已加引用)
            Dim 数量 As UInteger = 0
            If 播放器原生接口.读取扬声器校准数量(
                句柄.DangerousGetHandle(), 数量) <> 原生播放器结果.成功 Then Return Nothing
            数量 = Math.Min(数量, 24UI)
            Dim 列表 As New List(Of 声航扬声器校准)(CInt(数量))
            For 索引 = 0UI To 数量 - 1UI
                Dim 缓冲区 = Marshal.AllocHGlobal(扬声器校准字节数)
                Try
                    Marshal.WriteInt32(缓冲区, 0, 扬声器校准字节数)
                    Marshal.WriteInt32(缓冲区, 4, CInt(渲染接口版本))
                    If 播放器原生接口.读取扬声器校准(
                        句柄.DangerousGetHandle(), 索引, 缓冲区) <> 原生播放器结果.成功 Then Continue For
                    If Marshal.ReadInt32(缓冲区, 0) < 扬声器校准字节数 Then Continue For
                    Dim 原生 = Marshal.PtrToStructure(Of 原生扬声器校准)(缓冲区)
                    列表.Add(New 声航扬声器校准 With {
                        .标识 = 原生.扬声器,
                        .启用 = 原生.启用 <> 0UI,
                        .微调Db = 原生.微调Db,
                        .延迟Ms = 原生.延迟Ms,
                        .低音送出 = 原生.低音送出 <> 0UI,
                        .低音送出Db = 原生.低音送出Db
                    })
                Finally
                    Marshal.FreeHGlobal(缓冲区)
                End Try
            Next
            Return 列表
        Catch ex As ObjectDisposedException
            Return Nothing
        Catch ex As Exception
            Return Nothing
        Finally
            If 已加引用 Then 句柄.DangerousRelease()
        End Try
    End Function

    Friend Function 写入扬声器校准(值 As 声航扬声器校准) As Boolean
        If Not 扬声器校准可用 OrElse 值 Is Nothing Then Return False
        Dim 句柄 = 句柄提供器()
        If 句柄 Is Nothing OrElse 句柄.IsInvalid OrElse 句柄.IsClosed Then Return False
        Dim 已加引用 As Boolean = False
        Dim 缓冲区 As IntPtr = IntPtr.Zero
        Try
            句柄.DangerousAddRef(已加引用)
            Dim 原生 As New 原生扬声器校准 With {
                .大小 = 扬声器校准字节数,
                .版本 = 渲染接口版本,
                .扬声器 = 值.标识,
                .启用 = If(值.启用, 1UI, 0UI),
                .微调Db = 值.微调Db,
                .延迟Ms = 值.延迟Ms,
                .低音送出 = If(值.低音送出, 1UI, 0UI),
                .低音送出Db = 值.低音送出Db
            }
            缓冲区 = Marshal.AllocHGlobal(扬声器校准字节数)
            Marshal.StructureToPtr(原生, 缓冲区, False)
            Return 播放器原生接口.写入扬声器校准(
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

    Friend Function 重置扬声器校准() As Boolean
        If Not 扬声器校准可用 Then Return False
        Dim 句柄 = 句柄提供器()
        If 句柄 Is Nothing OrElse 句柄.IsInvalid OrElse 句柄.IsClosed Then Return False
        Dim 已加引用 As Boolean = False
        Try
            句柄.DangerousAddRef(已加引用)
            Return 播放器原生接口.重置扬声器校准(
                句柄.DangerousGetHandle()) = 原生播放器结果.成功
        Catch ex As ObjectDisposedException
            Return False
        Catch ex As Exception
            Return False
        Finally
            If 已加引用 Then 句柄.DangerousRelease()
        End Try
    End Function

    Friend Function 设置扬声器测试(标识 As UInteger, 模式 As UInteger,
        电平Db As Single, 启用 As Boolean) As Boolean
        If Not 扬声器校准可用 Then Return False
        Dim 句柄 = 句柄提供器()
        If 句柄 Is Nothing OrElse 句柄.IsInvalid OrElse 句柄.IsClosed Then Return False
        Dim 已加引用 As Boolean = False
        Try
            句柄.DangerousAddRef(已加引用)
            Return 播放器原生接口.设置扬声器测试(
                句柄.DangerousGetHandle(), 标识, 模式, 电平Db, 启用) = 原生播放器结果.成功
        Catch ex As ObjectDisposedException
            Return False
        Catch ex As Exception
            Return False
        Finally
            If 已加引用 Then 句柄.DangerousRelease()
        End Try
    End Function

    Friend Function 设置Iamf归一化(目标Lkfs As Single) As Boolean
        If Not Iamf可用 Then Return False
        Dim 句柄 = 句柄提供器()
        If 句柄 Is Nothing OrElse 句柄.IsInvalid OrElse 句柄.IsClosed Then Return False
        Dim 已加引用 As Boolean = False
        Try
            句柄.DangerousAddRef(已加引用)
            Return 播放器原生接口.设置空间Iamf归一化(
                句柄.DangerousGetHandle(), 目标Lkfs) = 原生播放器结果.成功
        Catch ex As ObjectDisposedException
            Return False
        Catch ex As Exception
            Return False
        Finally
            If 已加引用 Then 句柄.DangerousRelease()
        End Try
    End Function
End Class
