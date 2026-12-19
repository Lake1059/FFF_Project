Imports System.Runtime.InteropServices

''' <summary>声航窗口的只读场景模型。字段只描述内核/模块报告的事实，不含渲染决策。</summary>
Friend Enum 声航路由 As UInteger
    内核原生 = 0
    模块授权 = 1
    模块直通 = 2
    锁定 = 3
End Enum

Friend Enum 声航源类型 As UInteger
    声床 = 0
    对象 = 1
    HOA = 2
    辅助 = 3
End Enum

Friend NotInheritable Class 声航源
    Public 标识 As UInteger
    Public 类型 As 声航源类型
    Public 声道数 As UInteger
    Public 布局 As UInteger
    Public 位置X As Single
    Public 位置Y As Single
    Public 位置Z As Single
    Public 方位角 As Single
    Public 仰角 As Single
    Public 增益Db As Single
    Public 扩散 As Single
    Public 极坐标 As Boolean

    Friend ReadOnly Property 简短名称 As String
        Get
            Select Case 类型
                Case 声航源类型.对象 : Return $"对象 {标识}"
                Case 声航源类型.声床 : Return If(声道数 > 0, $"声床 {声道数}ch", "声床")
                Case 声航源类型.HOA : Return $"HOA {标识}"
                Case Else : Return $"辅助 {标识}"
            End Select
        End Get
    End Property
End Class

Friend NotInheritable Class 声航扬声器
    Public 标识 As UInteger
    Public 名称 As String = "CH"
    Public 位置X As Single
    Public 位置Y As Single
    Public 位置Z As Single
    Public 方位角 As Single
    Public 仰角 As Single
    Public 高度层 As Boolean
End Class

Friend NotInheritable Class 声航场景
    Public 路由 As 声航路由
    Public ReadOnly 源列表 As New List(Of 声航源)()
    Public ReadOnly 扬声器列表 As New List(Of 声航扬声器)()
    Public 头部追踪 As Boolean

    Friend ReadOnly Property 可编辑IAMF增益 As Boolean
        Get
            If 路由 <> 声航路由.内核原生 Then Return False
            For Each 源 In 源列表
                If 源.类型 = 声航源类型.对象 OrElse 源.类型 = 声航源类型.HOA Then Return True
            Next
            Return False
        End Get
    End Property
End Class

''' <summary>把 FFF3FP_GetSpatialScene 的 POD 结果复制成托管模型。</summary>
Friend NotInheritable Class 声航场景读取器
    Private Const 场景字节数 As Integer = 3872
    Private Const 源起始偏移 As Integer = 16
    Private Const 源字节数 As Integer = 60
    Private Const 尾部偏移 As Integer = 3856
    Private Const 扬声器布局字节数 As Integer = 976
    Private Const 扬声器项起始偏移 As Integer = 16
    Private Const 扬声器项字节数 As Integer = 40

    <StructLayout(LayoutKind.Sequential)>
    Private Structure 原生空间源
        Public 大小 As UInteger
        Public 版本 As UInteger
        Public 标识 As UInteger
        Public 类型 As UInteger
        Public 声道数 As UInteger
        Public 布局 As UInteger
        Public 位置X As Single
        Public 位置Y As Single
        Public 位置Z As Single
        Public 方位角 As Single
        Public 仰角 As Single
        Public 增益Db As Single
        Public 扩散 As Single
        Public 极坐标 As UInteger
        Public 保留 As UInteger
    End Structure

    <StructLayout(LayoutKind.Sequential)>
    Private Structure 原生场景尾部
        Public 听者方位角 As Single
        Public 听者仰角 As Single
        Public 听者距离 As Single
        Public 头部追踪 As UInteger
    End Structure

    ' FFF3FPSpatialSpeakerLayoutEntry: 40 字节，name 为 8 字节 ASCII。
    <StructLayout(LayoutKind.Sequential, CharSet:=CharSet.Ansi)>
    Private Structure 原生空间扬声器布局项
        Public 标识 As UInteger
        Public 高度层 As UInteger
        Public 位置X As Single
        Public 位置Y As Single
        Public 位置Z As Single
        Public 方位角 As Single
        Public 仰角 As Single
        <MarshalAs(UnmanagedType.ByValTStr, SizeConst:=8)> Public 名称 As String
        Public 保留 As UInteger
    End Structure

    Private ReadOnly 句柄提供器 As Func(Of 播放器原生句柄)

    Friend Sub New(句柄提供器值 As Func(Of 播放器原生句柄))
        ArgumentNullException.ThrowIfNull(句柄提供器值)
        句柄提供器 = 句柄提供器值
    End Sub

    Friend ReadOnly Property 可用 As Boolean
        Get
            Return 播放器原生接口.支持空间场景
        End Get
    End Property

    ''' <summary>没有会话、旧内核、调用失败都返回 Nothing；UI 据此隐藏或禁用入口。</summary>
    Friend Function 读取() As 声航场景
        If Not 可用 Then Return Nothing
        Dim 句柄 = 句柄提供器()
        If 句柄 Is Nothing OrElse 句柄.IsInvalid OrElse 句柄.IsClosed Then Return Nothing

        Dim 已加引用 As Boolean = False
        Dim 缓冲区 As IntPtr = IntPtr.Zero
        Try
            句柄.DangerousAddRef(已加引用)
            缓冲区 = Marshal.AllocHGlobal(场景字节数)
            Marshal.WriteInt32(缓冲区, 0, 场景字节数)
            Marshal.WriteInt32(缓冲区, 4, 1)
            Dim 结果 = 播放器原生接口.读取空间场景(句柄.DangerousGetHandle(), 缓冲区)
            If 结果 <> 原生播放器结果.成功 Then Return Nothing
            If Marshal.ReadInt32(缓冲区, 0) < 场景字节数 Then Return Nothing
            Dim 场景 = 解析(缓冲区)
            ' 场景里的声床声道数就是节目布局；由 native 直接给出扬声器
            ' 名称、方位/仰角和单位球位置，UI 不再自己编一套表。
            Dim 声床声道数 As UInteger = 0
            For Each 源 In 场景.源列表
                If 源.类型 = 声航源类型.声床 AndAlso 源.声道数 > 0UI Then
                    声床声道数 = 源.声道数
                    Exit For
                End If
            Next
            If 声床声道数 > 0UI Then
                Dim 扬声器 = 读取扬声器布局(声床声道数)
                If 扬声器 IsNot Nothing Then 场景.扬声器列表.AddRange(扬声器)
            End If
            Return 场景
        Catch ex As ObjectDisposedException
            Return Nothing
        Catch ex As Exception
            Return Nothing
        Finally
            If 缓冲区 <> IntPtr.Zero Then Marshal.FreeHGlobal(缓冲区)
            If 已加引用 Then 句柄.DangerousRelease()
        End Try
    End Function

    ''' <summary>读取 native 的静态布局表；旧内核或非法声道数返回 Nothing。</summary>
    Friend Function 读取扬声器布局(声道数 As UInteger) As List(Of 声航扬声器)
        If 声道数 = 0UI OrElse Not 播放器原生接口.支持空间扬声器布局 Then Return Nothing
        Dim 缓冲区 As IntPtr = IntPtr.Zero
        Try
            缓冲区 = Marshal.AllocHGlobal(扬声器布局字节数)
            Marshal.WriteInt32(缓冲区, 0, 扬声器布局字节数)
            Marshal.WriteInt32(缓冲区, 4, 1)
            Marshal.WriteInt32(缓冲区, 8, CInt(声道数))
            Marshal.WriteInt32(缓冲区, 12, 0)
            If 播放器原生接口.读取空间扬声器布局(声道数, 缓冲区) <> 原生播放器结果.成功 Then
                Return Nothing
            End If
            If Marshal.ReadInt32(缓冲区, 0) < 扬声器布局字节数 Then Return Nothing
            Dim 数量 = Math.Clamp(Marshal.ReadInt32(缓冲区, 8), 0, 24)
            Dim 结果 As New List(Of 声航扬声器)(数量)
            For 索引 = 0 To 数量 - 1
                Dim 原生 = Marshal.PtrToStructure(Of 原生空间扬声器布局项)(
                    IntPtr.Add(缓冲区, 扬声器项起始偏移 + 索引 * 扬声器项字节数))
                结果.Add(New 声航扬声器 With {
                    .标识 = 原生.标识,
                    .名称 = If(String.IsNullOrWhiteSpace(原生.名称), $"CH{索引 + 1}", 原生.名称),
                    .位置X = 原生.位置X,
                    .位置Y = 原生.位置Y,
                    .位置Z = 原生.位置Z,
                    .方位角 = 原生.方位角,
                    .仰角 = 原生.仰角,
                    .高度层 = 原生.高度层 <> 0UI
                })
            Next
            Return 结果
        Catch ex As Exception
            Return Nothing
        Finally
            If 缓冲区 <> IntPtr.Zero Then Marshal.FreeHGlobal(缓冲区)
        End Try
    End Function

    Friend Function 设置增益(元素标识 As UInteger, 增益Db As Single) As Boolean
        If Not 播放器原生接口.支持空间元素增益 Then Return False
        Dim 句柄 = 句柄提供器()
        If 句柄 Is Nothing OrElse 句柄.IsInvalid OrElse 句柄.IsClosed Then Return False
        Dim 已加引用 As Boolean = False
        Try
            句柄.DangerousAddRef(已加引用)
            Return 播放器原生接口.设置空间元素增益(
                句柄.DangerousGetHandle(), 元素标识, 增益Db) = 原生播放器结果.成功
        Catch ex As ObjectDisposedException
            Return False
        Catch ex As Exception
            Return False
        Finally
            If 已加引用 Then 句柄.DangerousRelease()
        End Try
    End Function

    Friend Function 设置静音(元素标识 As UInteger, 静音 As Boolean) As Boolean
        If Not 播放器原生接口.支持空间元素监听 Then Return False
        Return 执行监听操作(Function(句柄) 播放器原生接口.设置空间元素静音(句柄, 元素标识, 静音))
    End Function

    Friend Function 设置独奏(元素标识 As UInteger, 独奏 As Boolean) As Boolean
        If Not 播放器原生接口.支持空间元素监听 Then Return False
        Return 执行监听操作(Function(句柄) 播放器原生接口.设置空间元素独奏(句柄, 元素标识, 独奏))
    End Function

    Friend Function 清除独奏() As Boolean
        If Not 播放器原生接口.支持空间元素监听 Then Return False
        Return 执行监听操作(Function(句柄) 播放器原生接口.清除空间元素独奏(句柄))
    End Function

    Private Function 执行监听操作(操作 As Func(Of IntPtr, 原生播放器结果)) As Boolean
        Dim 句柄 = 句柄提供器()
        If 句柄 Is Nothing OrElse 句柄.IsInvalid OrElse 句柄.IsClosed Then Return False
        Dim 已加引用 As Boolean = False
        Try
            句柄.DangerousAddRef(已加引用)
            Return 操作(句柄.DangerousGetHandle()) = 原生播放器结果.成功
        Catch ex As ObjectDisposedException
            Return False
        Catch ex As Exception
            Return False
        Finally
            If 已加引用 Then 句柄.DangerousRelease()
        End Try
    End Function

    Private Shared Function 解析(缓冲区 As IntPtr) As 声航场景
        Dim 场景 As New 声航场景 With {
            .路由 = CType(CUInt(Marshal.ReadInt32(缓冲区, 8)), 声航路由)
        }
        Dim 源数量 = Math.Clamp(Marshal.ReadInt32(缓冲区, 12), 0, 64)
        For 索引 = 0 To 源数量 - 1
            Dim 原生 = Marshal.PtrToStructure(Of 原生空间源)(
                IntPtr.Add(缓冲区, 源起始偏移 + 索引 * 源字节数))
            Dim 源 As New 声航源 With {
                .标识 = 原生.标识,
                .类型 = CType(原生.类型, 声航源类型),
                .声道数 = 原生.声道数,
                .布局 = 原生.布局,
                .位置X = 原生.位置X,
                .位置Y = 原生.位置Y,
                .位置Z = 原生.位置Z,
                .方位角 = 原生.方位角,
                .仰角 = 原生.仰角,
                .增益Db = 原生.增益Db,
                .扩散 = 原生.扩散,
                .极坐标 = 原生.极坐标 <> 0UI
            }
            场景.源列表.Add(源)
        Next
        Dim 尾部 = Marshal.PtrToStructure(Of 原生场景尾部)(IntPtr.Add(缓冲区, 尾部偏移))
        场景.头部追踪 = 尾部.头部追踪 <> 0UI
        Return 场景
    End Function
End Class
