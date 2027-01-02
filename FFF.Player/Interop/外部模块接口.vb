Imports System.Runtime.InteropServices

' 外部模块门面：只保留中性入口，模块实现与注入在外部 DLL。

Friend Enum 外部授权状态 As Integer
    不可用 = 0
    已锁定 = 1
    就绪 = 2
End Enum

Friend Enum 外部解锁结果 As Integer
    被拒 = 0
    已接受 = 1
    已接受未落盘 = 2
    ''' <summary>模块缺席、没有 Authorization 能力或返回未知值：不是“码不对”，不能再让用户重试。</summary>
    无法提交 = 3
End Enum

Friend Enum 外部授权文本用途 As UInteger
    未授权解释 = 1UI
    ''' <summary>时间码输入框的标签。</summary>
    对话框标签 = 2UI
    票据存不下 = 3UI
    ''' <summary>连续失败后的锁定说明。</summary>
    锁定提示 = 4UI
    ''' <summary>仅保险箱可用、无回滚证明时的提示。</summary>
    仅保险箱提示 = 5UI
    ''' <summary>无法取得可信时间（需要联网校时）。</summary>
    时间不可信 = 6UI
    ''' <summary>检测到系统时钟回拨。</summary>
    时钟回拨 = 7UI
    ''' <summary>构建清单校验失败。</summary>
    清单校验失败 = 8UI
End Enum

''' <summary>descriptor.capabilities 的位掩码。</summary>
Friend Enum 外部模块能力位 As UInteger
    授权 = 1UI << 0
    音频渲染 = 1UI << 1
    音频直通 = 1UI << 2
    处理器 = 1UI << 3
    色彩分析 = 1UI << 4
    ''' <summary>模块自有的扩展设置项，宿主只渲染，不解释任何领域语义。</summary>
    扩展设置 = 1UI << 6
End Enum

''' <summary>getCapability 的能力编号。</summary>
Friend Enum 外部模块能力编号 As UInteger
    授权 = 1UI
    音频渲染 = 2UI
    音频直通 = 3UI
    处理器 = 4UI
    色彩分析 = 5UI
    扩展设置 = 7UI
End Enum

''' <summary>注入泵快照（184 B）。</summary>
<StructLayout(LayoutKind.Sequential)>
Friend Structure 注入状态
    Public 大小 As UInteger
    Public 运行 As UInteger
    Public 注入帧数 As ULong
    Public 未变帧数 As ULong
    Public 跳过帧数 As ULong
    Public 无据帧数 As ULong
    Public 末帧帧号 As Long
    Public 末帧峰值尼特 As Single
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=64)> Public 内容文本字节 As Byte()
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=64)> Public 合成文本字节 As Byte()
End Structure

<StructLayout(LayoutKind.Sequential)>
Friend Structure 外部模块描述符原生
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public Id As IntPtr
    Public 显示名称 As IntPtr
    Public 能力 As UInteger
    Public 需求 As UInteger
    Public 标志 As UInteger
End Structure

''' <summary>托管侧描述符：字符串已从模块内存立即拷贝，不保留跨调用指针。</summary>
Friend Structure 外部模块描述符
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public Id As String
    Public 显示名称 As String
    Public 能力 As UInteger
    Public 需求 As UInteger
    Public 标志 As UInteger
End Structure

<StructLayout(LayoutKind.Sequential)>
Friend Structure 外部模块Api
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public 上下文 As IntPtr
    Public 取描述符 As IntPtr
    Public 取能力 As IntPtr
End Structure

<StructLayout(LayoutKind.Sequential)>
Friend Structure 外部授权Api
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public 上下文 As IntPtr
    Public 取状态 As IntPtr
    Public 取文本 As IntPtr
    Public 提交 As IntPtr
End Structure

<StructLayout(LayoutKind.Sequential)>
Friend Structure 外部处理器状态
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public 运行 As UInteger
    Public 已处理帧数 As ULong
    Public 未变帧数 As ULong
    Public 跳过帧数 As ULong
    Public 无据帧数 As ULong
    Public 末帧帧号 As Long
    Public 末帧峰值尼特 As Single
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=64)> Public 状态文本字节 As Byte()
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=64)> Public 详情文本字节 As Byte()
End Structure

<StructLayout(LayoutKind.Sequential)>
Friend Structure 外部处理器Api
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public 上下文 As IntPtr
    Public 启动 As IntPtr
    Public 停止 As IntPtr
    Public 取状态 As IntPtr
End Structure

''' <summary>外部床渲染表镜像（56 B）。</summary>
<StructLayout(LayoutKind.Sequential)>
Friend Structure 音频渲染能力表
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public 上下文 As IntPtr
    Public 名称 As IntPtr
    Public 支持 As IntPtr
    Public 渲染 As IntPtr
    Public 复位 As IntPtr
    Public 释放 As IntPtr
End Structure

''' <summary>外部音频直通表镜像（48 B）。</summary>
<StructLayout(LayoutKind.Sequential)>
Friend Structure 音频直通能力表
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public 上下文 As IntPtr
    Public 描述 As IntPtr
    Public 打包 As IntPtr
    Public 复位 As IntPtr
    Public 释放 As IntPtr
End Structure

''' <summary>扩展设置项（核心 40 B，兼容旧模块；新模块可带 56 B 扩展尾）。
''' 字符串是模块内存，取项时立即拷贝；kind 0 = 布尔开关，kind 1 = 单选，
''' kind 2 = 只读状态行；扩展尾携带换行分隔的选项和启用标志。</summary>
<StructLayout(LayoutKind.Sequential)>
Friend Structure 外部设置项原生
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public 标识 As IntPtr
    Public 标题 As IntPtr
    Public 说明 As IntPtr
    Public 类型 As UInteger
    Public 默认值 As UInteger
    Public 选项列表 As IntPtr
    Public 标志 As UInteger
    Public 保留 As UInteger
End Structure

''' <summary>扩展设置能力表（48 B），镜像模块 FffHubSettingsApi。</summary>
<StructLayout(LayoutKind.Sequential)>
Friend Structure 扩展设置能力表
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public 上下文 As IntPtr
    Public 项目数 As IntPtr
    Public 取项目 As IntPtr
    Public 取值 As IntPtr
    Public 设值 As IntPtr
End Structure

''' <summary>托管侧设置项。</summary>
Friend Structure 外部设置项
    Public 标识 As String
    Public 标题 As String
    Public 说明 As String
    Public 类型 As UInteger
    Public 值 As Boolean
    Public 选择索引 As Integer
    Public 选项 As IReadOnlyList(Of String)
    Public 启用 As Boolean
End Structure

<UnmanagedFunctionPointer(CallingConvention.Cdecl)>
Friend Delegate Function 取外部模块Api原型(abiVersion As UInteger, ByRef outApi As 外部模块Api) As Integer

<UnmanagedFunctionPointer(CallingConvention.Cdecl)>
Friend Delegate Function 取外部描述符原型(context As IntPtr, ByRef outDescriptor As 外部模块描述符原生) As Integer

<UnmanagedFunctionPointer(CallingConvention.Cdecl)>
Friend Delegate Function 取外部能力原型(context As IntPtr, capability As UInteger,
                                           version As UInteger, ByRef outTable As IntPtr) As Integer

<UnmanagedFunctionPointer(CallingConvention.Cdecl)>
Friend Delegate Function 外部授权取状态原型(context As IntPtr) As Integer

<UnmanagedFunctionPointer(CallingConvention.Cdecl)>
Friend Delegate Function 外部授权取文本原型(context As IntPtr, 用途 As UInteger) As IntPtr

<UnmanagedFunctionPointer(CallingConvention.Cdecl)>
Friend Delegate Function 外部授权提交原型(context As IntPtr, 代码UTF8 As IntPtr) As Integer

<UnmanagedFunctionPointer(CallingConvention.Cdecl)>
Friend Delegate Function 外部处理器启动原型(context As IntPtr, 会话句柄 As IntPtr) As Integer

<UnmanagedFunctionPointer(CallingConvention.Cdecl)>
Friend Delegate Sub 外部处理器停止原型(context As IntPtr)

<UnmanagedFunctionPointer(CallingConvention.Cdecl)>
Friend Delegate Sub 外部处理器取状态原型(context As IntPtr, ByRef 状态 As 外部处理器状态)

<UnmanagedFunctionPointer(CallingConvention.Cdecl)>
Friend Delegate Function 设置项目数原型(context As IntPtr) As UInteger

<UnmanagedFunctionPointer(CallingConvention.Cdecl)>
Friend Delegate Function 设置取项原型(context As IntPtr, index As UInteger,
                                       ByRef 项 As 外部设置项原生) As Integer

<UnmanagedFunctionPointer(CallingConvention.Cdecl)>
Friend Delegate Function 设置取值原型(context As IntPtr, idUtf8 As IntPtr,
                                       ByRef 值 As UInteger) As Integer

<UnmanagedFunctionPointer(CallingConvention.Cdecl)>
Friend Delegate Function 设置设值原型(context As IntPtr, idUtf8 As IntPtr,
                                       值 As UInteger) As Integer

''' <summary>中性外部模块实例的统一接口。</summary>
Friend Interface 外部模块实例
    Inherits IDisposable

    ReadOnly Property 描述符 As 外部模块描述符
    ReadOnly Property 处理器可用 As Boolean
    ReadOnly Property 音频表所有权已转移 As Boolean
    ReadOnly Property 直通表所有权已转移 As Boolean
    Sub 标记音频表所有权已转移()
    Sub 标记直通表所有权已转移()
    Function 尝试取音频渲染表(ByRef 原因 As String) As Nullable(Of 音频渲染能力表)
    Function 尝试取音频直通表(ByRef 原因 As String) As Nullable(Of 音频直通能力表)
    ''' <summary>模块自有的扩展设置项；模块缺席/未授权/未声明能力时返回空表。</summary>
    Function 读取扩展设置(ByRef 原因 As String) As IReadOnlyList(Of 外部设置项)
    ''' <summary>把某个开关的新值交回模块；返回值表示模块是否接受。</summary>
    Function 设置扩展开关(标识 As String, 值 As Boolean, ByRef 原因 As String) As Boolean
    ''' <summary>把单选项的新索引交回模块；返回 false 表示模块拒绝或列表已变化。</summary>
    Function 设置扩展选择(标识 As String, 值 As UInteger, ByRef 原因 As String) As Boolean
    Function 启动处理器(会话句柄 As IntPtr) As Boolean
    Function 停止处理器(会话句柄 As IntPtr) As Boolean
    Function 读取注入状态(ByRef 状态 As 注入状态) As Boolean
    Function 授权状态() As 外部授权状态
    Function 授权文本(用途 As 外部授权文本用途, Optional 目录覆盖 As String = Nothing) As String
    Function 提交解锁码(码 As String, ByRef 详情 As String) As 外部解锁结果
End Interface

''' <summary>中性入口模块实现：只认 descriptor + getCapability，不认旧导出名。</summary>
Friend Class NeutralExternalModule
    Implements 外部模块实例, IDisposable

    Private ReadOnly _模块 As IntPtr
    Private ReadOnly _api As 外部模块Api
    Private ReadOnly _描述符 As 外部模块描述符
    Private ReadOnly _取描述符 As 取外部描述符原型
    Private ReadOnly _取能力 As 取外部能力原型

    Private _授权 As Nullable(Of 外部授权Api)
    Private _授权取状态 As 外部授权取状态原型
    Private _授权取文本 As 外部授权取文本原型
    Private _授权提交 As 外部授权提交原型

    ' 处理器的 stop 只有模块上下文参数。交接前先停止上一会话，随后只允许当前会话停止它。
    Private Shared ReadOnly 处理器交接锁 As New Object()
    Private Shared ReadOnly 处理器归属 As New Dictionary(Of IntPtr, NeutralExternalModule)()
    Private _处理器会话 As IntPtr
    Private _处理器 As Nullable(Of 外部处理器Api)
    Private _处理器启动 As 外部处理器启动原型
    Private _处理器停止 As 外部处理器停止原型
    Private _处理器取状态 As 外部处理器取状态原型

    Private _音频表 As Nullable(Of 音频渲染能力表)
    Private _直通表 As Nullable(Of 音频直通能力表)
    Private _设置表 As Nullable(Of 扩展设置能力表)

    Private _音频所有权 As Boolean
    Private _直通所有权 As Boolean
    Private ReadOnly _锁 As New Object()
    Private _已释放 As Boolean

    Friend Sub New(模块 As IntPtr, api As 外部模块Api, 描述符 As 外部模块描述符)
        _模块 = 模块
        _api = api
        _描述符 = 描述符
        _取描述符 = CType(Marshal.GetDelegateForFunctionPointer(api.取描述符, GetType(取外部描述符原型)), 取外部描述符原型)
        _取能力 = CType(Marshal.GetDelegateForFunctionPointer(api.取能力, GetType(取外部能力原型)), 取外部能力原型)
        尝试绑定授权()
        尝试绑定处理器()
    End Sub

    Public ReadOnly Property 描述符 As 外部模块描述符 Implements 外部模块实例.描述符
        Get
            Return _描述符
        End Get
    End Property

    Public ReadOnly Property 处理器可用 As Boolean Implements 外部模块实例.处理器可用
        Get
            If Not _处理器.HasValue Then
                ' 模块的处理器能力门控在 IsAuthorized() 上，而首次加载时票证解锁可能是
                ' 异步完成的：构造期绑定会读到未就绪并永久缺席，即使随后授权状态已就绪。
                ' 这里在查询时按需重绑一次，已释放或仍未授权时保持缺席。
                SyncLock _锁
                    If Not _已释放 AndAlso Not _处理器.HasValue Then 尝试绑定处理器()
                End SyncLock
            End If
            Return _处理器.HasValue
        End Get
    End Property

    Public ReadOnly Property 音频表所有权已转移 As Boolean Implements 外部模块实例.音频表所有权已转移
        Get
            Return _音频所有权
        End Get
    End Property

    Public ReadOnly Property 直通表所有权已转移 As Boolean Implements 外部模块实例.直通表所有权已转移
        Get
            Return _直通所有权
        End Get
    End Property

    Public Sub 标记音频表所有权已转移() Implements 外部模块实例.标记音频表所有权已转移
        SyncLock _锁
            _音频所有权 = True
        End SyncLock
    End Sub

    Public Sub 标记直通表所有权已转移() Implements 外部模块实例.标记直通表所有权已转移
        SyncLock _锁
            _直通所有权 = True
        End SyncLock
    End Sub

    Private Sub 尝试绑定授权()
        If (_描述符.能力 And CUInt(外部模块能力位.授权)) = 0UI Then Return
        Dim 指针 As IntPtr = IntPtr.Zero
        If Not Try取能力(CUInt(外部模块能力编号.授权), 1UI, 指针) Then Return
        Dim 表 = CType(Marshal.PtrToStructure(指针, GetType(外部授权Api)), 外部授权Api)
        If 表.大小 < CUInt(Marshal.SizeOf(Of 外部授权Api)()) OrElse 表.版本 <> 1UI OrElse
           表.上下文 = IntPtr.Zero OrElse 表.取状态 = IntPtr.Zero Then Return
        _授权 = 表
        _授权取状态 = CType(Marshal.GetDelegateForFunctionPointer(表.取状态, GetType(外部授权取状态原型)), 外部授权取状态原型)
        If 表.取文本 <> IntPtr.Zero Then
            _授权取文本 = CType(Marshal.GetDelegateForFunctionPointer(表.取文本, GetType(外部授权取文本原型)), 外部授权取文本原型)
        End If
        If 表.提交 <> IntPtr.Zero Then
            _授权提交 = CType(Marshal.GetDelegateForFunctionPointer(表.提交, GetType(外部授权提交原型)), 外部授权提交原型)
        End If
    End Sub

    Private Sub 尝试绑定处理器()
        If (_描述符.能力 And CUInt(外部模块能力位.处理器)) = 0UI Then Return
        Dim 指针 As IntPtr = IntPtr.Zero
        If Not Try取能力(CUInt(外部模块能力编号.处理器), 1UI, 指针) Then Return
        Dim 表 = CType(Marshal.PtrToStructure(指针, GetType(外部处理器Api)), 外部处理器Api)
        If 表.大小 < CUInt(Marshal.SizeOf(Of 外部处理器Api)()) OrElse 表.版本 <> 1UI OrElse
           表.上下文 = IntPtr.Zero OrElse 表.启动 = IntPtr.Zero OrElse
           表.停止 = IntPtr.Zero OrElse 表.取状态 = IntPtr.Zero Then Return
        _处理器 = 表
        _处理器启动 = CType(Marshal.GetDelegateForFunctionPointer(表.启动, GetType(外部处理器启动原型)), 外部处理器启动原型)
        _处理器停止 = CType(Marshal.GetDelegateForFunctionPointer(表.停止, GetType(外部处理器停止原型)), 外部处理器停止原型)
        _处理器取状态 = CType(Marshal.GetDelegateForFunctionPointer(表.取状态, GetType(外部处理器取状态原型)), 外部处理器取状态原型)
    End Sub

    Private Function Try取能力(能力 As UInteger, 版本 As UInteger, ByRef 表指针 As IntPtr) As Boolean
        表指针 = IntPtr.Zero
        Try
            Return _取能力.Invoke(_api.上下文, 能力, 版本, 表指针) = 0 AndAlso 表指针 <> IntPtr.Zero
        Catch
            Return False
        End Try
    End Function

    Public Function 尝试取音频渲染表(ByRef 原因 As String) As Nullable(Of 音频渲染能力表) Implements 外部模块实例.尝试取音频渲染表
        原因 = Nothing
        SyncLock _锁
            If _已释放 Then Return Nothing
            If (_描述符.能力 And CUInt(外部模块能力位.音频渲染)) = 0UI Then
                原因 = "descriptor 未声明 AudioRender 能力"
                Return Nothing
            End If
            Dim 指针 As IntPtr = IntPtr.Zero
            If Not Try取能力(CUInt(外部模块能力编号.音频渲染), 1UI, 指针) Then
                原因 = "getCapability(AudioRender) 失败"
                Return Nothing
            End If
            Dim 表 As 音频渲染能力表
            Try
                表 = CType(Marshal.PtrToStructure(指针, GetType(音频渲染能力表)), 音频渲染能力表)
            Catch ex As Exception
                原因 = "AudioRender 表读取异常 " & ex.GetType().Name
                Return Nothing
            End Try
            If 表.大小 < 56UI OrElse 表.版本 <> 1UI OrElse 表.上下文 = IntPtr.Zero OrElse
               表.支持 = IntPtr.Zero OrElse 表.渲染 = IntPtr.Zero OrElse 表.复位 = IntPtr.Zero Then
                原因 = "AudioRender 表不合格（size=" & 表.大小.ToString() & " version=" & 表.版本.ToString() & "）"
                Return Nothing
            End If
            ' 内核撤表会销毁 context，每次交付必须重新握手。
            _音频表 = 表
            Return _音频表
        End SyncLock
    End Function

    Public Function 尝试取音频直通表(ByRef 原因 As String) As Nullable(Of 音频直通能力表) Implements 外部模块实例.尝试取音频直通表
        原因 = Nothing
        SyncLock _锁
            If _已释放 Then Return Nothing
            If (_描述符.能力 And CUInt(外部模块能力位.音频直通)) = 0UI Then
                原因 = "descriptor 未声明 AudioPassthrough 能力"
                Return Nothing
            End If
            Dim 指针 As IntPtr = IntPtr.Zero
            If Not Try取能力(CUInt(外部模块能力编号.音频直通), 1UI, 指针) Then
                原因 = "getCapability(AudioPassthrough) 失败"
                Return Nothing
            End If
            Dim 表 As 音频直通能力表
            Try
                表 = CType(Marshal.PtrToStructure(指针, GetType(音频直通能力表)), 音频直通能力表)
            Catch ex As Exception
                原因 = "AudioPassthrough 表读取异常 " & ex.GetType().Name
                Return Nothing
            End Try
            If 表.大小 < 48UI OrElse 表.版本 <> 1UI OrElse 表.上下文 = IntPtr.Zero OrElse
               表.描述 = IntPtr.Zero OrElse 表.打包 = IntPtr.Zero OrElse 表.复位 = IntPtr.Zero Then
                原因 = "AudioPassthrough 表不合格（size=" & 表.大小.ToString() & " version=" & 表.版本.ToString() & "）"
                Return Nothing
            End If
            _直通表 = 表
            Return _直通表
        End SyncLock
    End Function

    ''' <summary>只回答扩展设置能力是否存在；不读取设置项，不解释原因。</summary>
    Friend Function 扩展设置能力存在(ByRef 原因 As String) As Boolean
        Return 尝试取扩展设置表(原因).HasValue
    End Function

    Public Function 读取扩展设置(ByRef 原因 As String) As IReadOnlyList(Of 外部设置项) Implements 外部模块实例.读取扩展设置
        原因 = Nothing
        Dim 表 = 尝试取扩展设置表(原因)
        If Not 表.HasValue Then Return Array.Empty(Of 外部设置项)()
        Try
            Dim 计数 = CType(Marshal.GetDelegateForFunctionPointer(表.Value.项目数, GetType(设置项目数原型)), 设置项目数原型)
            Dim 取项 = CType(Marshal.GetDelegateForFunctionPointer(表.Value.取项目, GetType(设置取项原型)), 设置取项原型)
            Dim 取值 = CType(Marshal.GetDelegateForFunctionPointer(表.Value.取值, GetType(设置取值原型)), 设置取值原型)
            Dim 数量 = Math.Min(CInt(计数.Invoke(表.Value.上下文)), 32)
            Dim 列表 As New List(Of 外部设置项)(数量)
            For i = 0 To 数量 - 1
                Dim 原生 As New 外部设置项原生 With {
                    .大小 = CUInt(Marshal.SizeOf(Of 外部设置项原生)())}
                If 取项.Invoke(表.Value.上下文, CUInt(i), 原生) <> 0 Then Continue For
                If 原生.大小 < 40UI OrElse 原生.版本 <> 1UI Then
                    原因 = "扩展设置项尺寸/版本不合格（size=" & 原生.大小.ToString() &
                        " version=" & 原生.版本.ToString() & "）"
                    Continue For
                End If
                Dim 标识 = If(原生.标识 = IntPtr.Zero, "", Marshal.PtrToStringUTF8(原生.标识))
                If String.IsNullOrEmpty(标识) Then Continue For
                Dim 值 As UInteger = 原生.默认值
                Dim 标识指针 = Marshal.StringToCoTaskMemUTF8(标识)
                Try
                    If 取值.Invoke(表.Value.上下文, 标识指针, 值) <> 0 Then 值 = 原生.默认值
                Finally
                    Marshal.FreeCoTaskMem(标识指针)
                End Try

                Dim 选项 As IReadOnlyList(Of String) = Array.Empty(Of String)()
                If 原生.大小 >= 48UI AndAlso 原生.选项列表 <> IntPtr.Zero Then
                    Dim 选项文本 = Marshal.PtrToStringUTF8(原生.选项列表)
                    If Not String.IsNullOrEmpty(选项文本) Then
                        Dim 解析 As New List(Of String)()
                        For Each 行 In 选项文本.Split(New Char() {ControlChars.Lf})
                            Dim 文本 = 行.TrimEnd(ControlChars.Cr)
                            If 文本.Length > 0 Then 解析.Add(文本)
                        Next
                        选项 = 解析
                    End If
                End If
                Dim 启用 As Boolean = True
                If 原生.大小 >= 56UI Then
                    启用 = (原生.标志 And 1UI) <> 0UI
                End If
                Dim 选择索引 As Integer = -1
                If 原生.类型 = 1UI AndAlso 值 <> UInteger.MaxValue AndAlso
                   值 <= CUInt(Integer.MaxValue) Then
                    选择索引 = CInt(值)
                End If
                列表.Add(New 外部设置项 With {
                    .标识 = 标识,
                    .标题 = If(原生.标题 = IntPtr.Zero, 标识, Marshal.PtrToStringUTF8(原生.标题)),
                    .说明 = If(原生.说明 = IntPtr.Zero, "", Marshal.PtrToStringUTF8(原生.说明)),
                    .类型 = 原生.类型,
                    .值 = 值 <> 0UI,
                    .选择索引 = 选择索引,
                    .选项 = 选项,
                    .启用 = 启用})
            Next
            Return 列表
        Catch ex As Exception
            原因 = "扩展设置读取异常 " & ex.GetType().Name
            Return Array.Empty(Of 外部设置项)()
        End Try
    End Function

    Public Function 设置扩展开关(标识 As String, 值 As Boolean, ByRef 原因 As String) As Boolean Implements 外部模块实例.设置扩展开关
        Return 设置扩展值(标识, If(值, 1UI, 0UI), 原因)
    End Function

    Public Function 设置扩展选择(标识 As String, 值 As UInteger, ByRef 原因 As String) As Boolean Implements 外部模块实例.设置扩展选择
        Return 设置扩展值(标识, 值, 原因)
    End Function

    Private Function 设置扩展值(标识 As String, 值 As UInteger, ByRef 原因 As String) As Boolean
        原因 = Nothing
        If String.IsNullOrEmpty(标识) Then
            原因 = "设置项标识为空"
            Return False
        End If
        Dim 表 = 尝试取扩展设置表(原因)
        If Not 表.HasValue Then Return False
        Dim 设值 = CType(Marshal.GetDelegateForFunctionPointer(表.Value.设值, GetType(设置设值原型)), 设置设值原型)
        Dim 标识指针 = Marshal.StringToCoTaskMemUTF8(标识)
        Try
            Dim 码 = 设值.Invoke(表.Value.上下文, 标识指针, 值)
            If 码 <> 0 Then
                原因 = "模块拒绝该设置项（" & 码.ToString() & "）"
                Return False
            End If
            Return True
        Finally
            Marshal.FreeCoTaskMem(标识指针)
        End Try
    End Function

    Private Function 尝试取扩展设置表(ByRef 原因 As String) As Nullable(Of 扩展设置能力表)
        原因 = Nothing
        SyncLock _锁
            If _已释放 Then Return Nothing
            If _设置表.HasValue Then Return _设置表
            If (_描述符.能力 And CUInt(外部模块能力位.扩展设置)) = 0UI Then
                原因 = "descriptor 未声明扩展设置能力"
                Return Nothing
            End If
            Dim 指针 As IntPtr = IntPtr.Zero
            If Not Try取能力(CUInt(外部模块能力编号.扩展设置), 1UI, 指针) Then
                原因 = "getCapability(扩展设置) 失败"
                Return Nothing
            End If
            Dim 表 As 扩展设置能力表
            Try
                表 = CType(Marshal.PtrToStructure(指针, GetType(扩展设置能力表)), 扩展设置能力表)
            Catch ex As Exception
                原因 = "扩展设置表读取异常 " & ex.GetType().Name
                Return Nothing
            End Try
            If 表.大小 < 48UI OrElse 表.版本 <> 1UI OrElse 表.上下文 = IntPtr.Zero OrElse
               表.项目数 = IntPtr.Zero OrElse 表.取项目 = IntPtr.Zero OrElse
               表.取值 = IntPtr.Zero OrElse 表.设值 = IntPtr.Zero Then
                原因 = "扩展设置表不合格（size=" & 表.大小.ToString() & " version=" & 表.版本.ToString() & "）"
                Return Nothing
            End If
            _设置表 = 表
            Return _设置表
        End SyncLock
    End Function

    Public Function 启动处理器(会话句柄 As IntPtr) As Boolean Implements 外部模块实例.启动处理器
        If 会话句柄 = IntPtr.Zero OrElse Not 处理器可用 Then Return False
        SyncLock 处理器交接锁
            SyncLock _锁
                If _已释放 Then Return False
                Try
                    If _处理器会话 = 会话句柄 Then
                        Dim 状态 As New 外部处理器状态()
                        If 读取中性状态(状态) AndAlso 状态.运行 <> 0UI Then Return True
                    End If
                    Dim 上一实例 As NeutralExternalModule = Nothing
                    If 处理器归属.TryGetValue(_模块, 上一实例) AndAlso
                        Not 上一实例.停止处理器(上一实例._处理器会话) Then Return False
                    If _处理器启动.Invoke(_处理器.Value.上下文, 会话句柄) <> 0 Then Return False
                    _处理器会话 = 会话句柄
                    处理器归属(_模块) = Me
                    Return True
                Catch
                    Return False
                End Try
            End SyncLock
        End SyncLock
    End Function

    Public Function 停止处理器(会话句柄 As IntPtr) As Boolean Implements 外部模块实例.停止处理器
        SyncLock 处理器交接锁
            SyncLock _锁
                If _已释放 OrElse _处理器会话 = IntPtr.Zero OrElse _处理器会话 <> 会话句柄 Then Return False
                Try
                    _处理器停止.Invoke(_处理器.Value.上下文)
                    _处理器会话 = IntPtr.Zero
                    处理器归属.Remove(_模块)
                    Return True
                Catch
                    Return False
                End Try
            End SyncLock
        End SyncLock
    End Function

    Private Function 读取中性状态(ByRef 状态 As 外部处理器状态) As Boolean
        状态.大小 = CUInt(Marshal.SizeOf(Of 外部处理器状态)())
        状态.版本 = 1UI
        If Not _处理器.HasValue Then Return False
        Dim 处理器 = _处理器
        Try
            _处理器取状态.Invoke(处理器.Value.上下文, 状态)
            Return True
        Catch
            Return False
        End Try
    End Function

    Public Function 读取注入状态(ByRef 状态 As 注入状态) As Boolean Implements 外部模块实例.读取注入状态
        状态 = New 注入状态 With {.末帧帧号 = -1L}
        SyncLock _锁
            If _已释放 OrElse _处理器会话 = IntPtr.Zero Then Return False
            Dim 中性 As New 外部处理器状态()
            If Not 读取中性状态(中性) Then Return False
            状态.大小 = CUInt(Marshal.SizeOf(Of 注入状态)())
            状态.运行 = 中性.运行
            状态.注入帧数 = 中性.已处理帧数
            状态.未变帧数 = 中性.未变帧数
            状态.跳过帧数 = 中性.跳过帧数
            状态.无据帧数 = 中性.无据帧数
            状态.末帧帧号 = 中性.末帧帧号
            状态.末帧峰值尼特 = 中性.末帧峰值尼特
            If 中性.状态文本字节 IsNot Nothing Then
                状态.内容文本字节 = DirectCast(中性.状态文本字节.Clone(), Byte())
            End If
            If 中性.详情文本字节 IsNot Nothing Then
                状态.合成文本字节 = DirectCast(中性.详情文本字节.Clone(), Byte())
            End If
            Return True
        End SyncLock
    End Function

    Public Function 授权状态() As 外部授权状态 Implements 外部模块实例.授权状态
        SyncLock _锁
            If _已释放 Then Return 外部授权状态.不可用
            If Not _授权.HasValue Then
                ' 没有 Authorization 能力 = 不需要激活。
                Return If(_处理器.HasValue OrElse (_描述符.能力 And CUInt(外部模块能力位.音频渲染)) <> 0UI,
                          外部授权状态.就绪, 外部授权状态.不可用)
            End If
            Try
                Select Case _授权取状态.Invoke(_授权.Value.上下文)
                    Case 1
                        Return 外部授权状态.已锁定
                    Case 2
                        Return 外部授权状态.就绪
                    Case Else
                        Return 外部授权状态.不可用
                End Select
            Catch
                Return 外部授权状态.不可用
            End Try
        End SyncLock
    End Function

    Public Function 授权文本(用途 As 外部授权文本用途, Optional 目录覆盖 As String = Nothing) As String Implements 外部模块实例.授权文本
        SyncLock _锁
            If _已释放 Then Return String.Empty
            If Not _授权.HasValue OrElse _授权取文本 Is Nothing Then Return String.Empty
            Try
                Dim 指针 = _授权取文本.Invoke(_授权.Value.上下文, CUInt(用途))
                If 指针 = IntPtr.Zero Then Return String.Empty
                Return Marshal.PtrToStringUTF8(指针)
            Catch
                Return String.Empty
            End Try
        End SyncLock
    End Function

    Public Function 提交解锁码(码 As String, ByRef 详情 As String) As 外部解锁结果 Implements 外部模块实例.提交解锁码
        详情 = Nothing
        SyncLock _锁
            If _已释放 Then
                详情 = "模块实例已释放"
                Return 外部解锁结果.无法提交
            End If
            If Not _授权.HasValue OrElse _授权提交 Is Nothing Then
                详情 = "模块没有可用的 Authorization 能力"
                Return 外部解锁结果.无法提交
            End If
            Dim 文本句柄 As IntPtr = IntPtr.Zero
            Try
                文本句柄 = Marshal.StringToCoTaskMemUTF8(If(码, String.Empty))
                Select Case _授权提交.Invoke(_授权.Value.上下文, 文本句柄)
                    Case 1
                        Return 外部解锁结果.已接受
                    Case 2
                        Return 外部解锁结果.已接受未落盘
                    Case 0
                        Return 外部解锁结果.被拒
                    Case Else
                        详情 = "模块返回未知解锁结果"
                        Return 外部解锁结果.无法提交
                End Select
            Catch ex As Exception
                详情 = "提交异常 " & ex.GetType().Name
                Return 外部解锁结果.无法提交
            Finally
                If 文本句柄 <> IntPtr.Zero Then Marshal.FreeCoTaskMem(文本句柄)
            End Try
        End SyncLock
    End Function

    Public Sub Dispose() Implements IDisposable.Dispose
        Dim 需要保留 As Boolean
        SyncLock 处理器交接锁
            SyncLock _锁
                If _已释放 Then Return
                If _处理器会话 <> IntPtr.Zero Then 停止处理器(_处理器会话)
                _已释放 = True
                需要保留 = _处理器会话 <> IntPtr.Zero OrElse _音频所有权 OrElse _直通所有权
            End SyncLock
        End SyncLock
        If 需要保留 Then Return
        If _模块 <> IntPtr.Zero Then
            Try
                FreeLibrary(_模块)
            Catch ex As DllNotFoundException
            End Try
        End If
    End Sub
End Class

' 中性入口装载与通用目录发现

Friend Module 外部模块接口

    ''' <summary>把状态里一段 NUL 结尾的 UTF-8 文本拷成托管串（空段/缺省答空串）。</summary>
    Friend Function 注入文本(字节 As Byte()) As String
        If 字节 Is Nothing Then Return String.Empty
        Dim 结束 = Array.IndexOf(字节, CByte(0))
        If 结束 < 0 Then 结束 = 字节.Length
        If 结束 <= 0 Then Return String.Empty
        Return System.Text.Encoding.UTF8.GetString(字节, 0, 结束)
    End Function

    Friend Const 中性入口名 As String = "FFF3FP_ExternalModuleGetApi"
    Friend Const 中性Abi版本 As UInteger = 1UI
    Friend Const 生产模块文件名 As String = "FFF.HDRdp.Test.dll"
    Friend Const 模块文件名环境变量 As String = "FFF3FP_EXTERNAL_MODULE_FILE"
    Friend Const 模块目录环境变量 As String = "FFF3FP_MODULE_DIR"

    ''' <summary>
    ''' 环境变量覆盖只供测试进程显式开启；正常启动不读取这两个变量，
    ''' 避免一次外部进程设置就能把任意 DLL 指给 LoadLibrary。
    ''' </summary>
    Private 允许测试模块覆盖 As Boolean

    Friend Sub 启用测试模块覆盖()
        允许测试模块覆盖 = True
    End Sub

    Friend Function 生产模块文件名匹配(文件名 As String) As Boolean
        Return Not String.IsNullOrEmpty(文件名) AndAlso
            String.Equals(文件名, 生产模块文件名, StringComparison.OrdinalIgnoreCase)
    End Function

    Friend Enum 模块在场形态
        缺席 = 0
        已锁定 = 2
        就绪 = 3
    End Enum

    Friend Enum 解锁结果
        被拒 = 0
        已接受 = 1
        已接受未落盘 = 2
        ''' <summary>没提交到模块 / 没有解锁入口 / 模块返回未知值：与“码不对”分开。</summary>
        无法提交 = 3
    End Enum

    Private Const 改变搜索路径旗标 As UInteger = &H8UI

    <DllImport("kernel32.dll", CharSet:=CharSet.Unicode, SetLastError:=True)>
    Private Function LoadLibraryExW(文件名 As String, 文件 As IntPtr, 旗标 As UInteger) As IntPtr
    End Function

    <DllImport("kernel32.dll", SetLastError:=True)>
    Private Function GetProcAddress(模块 As IntPtr, 名称 As String) As IntPtr
    End Function

    <DllImport("kernel32.dll", SetLastError:=True)>
    Friend Function FreeLibrary(模块 As IntPtr) As Boolean
    End Function

    Private ReadOnly 中性保留锁 As New Object()
    Private ReadOnly 保留的中性模块 As New List(Of NeutralExternalModule)

    Friend Function 探测(ByRef 原因 As String, Optional 目录覆盖 As String = Nothing) As 模块在场形态
        原因 = Nothing
        Dim 中性原因 As String = Nothing
        Dim 中性 = 尝试装载中性模块(中性原因, 目录覆盖)
        If 中性 Is Nothing Then
            原因 = 中性原因
            Return 模块在场形态.缺席
        End If
        Try
            Select Case 中性.授权状态()
                Case 外部授权状态.已锁定
                    Return 模块在场形态.已锁定
                Case 外部授权状态.就绪
                    Return 模块在场形态.就绪
                Case Else
                    If 中性.处理器可用 Then Return 模块在场形态.就绪
                    Return 模块在场形态.缺席
            End Select
        Finally
            中性.Dispose()
        End Try
    End Function

    Friend Function 尝试装载(ByRef 原因 As String, Optional 目录覆盖 As String = Nothing) As 外部模块实例
        原因 = Nothing
        Dim 中性原因 As String = Nothing
        Dim 中性 = 尝试装载中性模块(中性原因, 目录覆盖)
        If 中性 Is Nothing Then 原因 = 中性原因
        Return 中性
    End Function

    ''' <summary>只用来决定高级页是否存在；不返回原因，也不读取模块文案。</summary>
    Friend Function 扩展设置可用() As Boolean
        Dim 原因 As String = Nothing
        Dim 中性 = 尝试装载中性模块(原因)
        If 中性 Is Nothing Then Return False
        Try
            Return 中性.扩展设置能力存在(原因)
        Finally
            中性.Dispose()
        End Try
    End Function

    Friend Function 模块在盘上(Optional 目录覆盖 As String = Nothing) As Boolean
        Dim 原因 As String = Nothing
        Dim 中性 = 尝试装载中性模块(原因, 目录覆盖)
        If 中性 Is Nothing Then Return False
        中性.Dispose()
        Return True
    End Function

    Friend Function 显示名称(Optional 目录覆盖 As String = Nothing) As String
        Dim 原因 As String = Nothing
        Dim 中性 = 尝试装载中性模块(原因, 目录覆盖)
        If 中性 Is Nothing Then Return "可选扩展模块"
        Try
            If Not String.IsNullOrWhiteSpace(中性.描述符.显示名称) Then Return 中性.描述符.显示名称
        Finally
            中性.Dispose()
        End Try
        Return "可选扩展模块"
    End Function

    ''' <summary>V3 时间码为 6 个英文单词；合并空白并转小写后交给模块做词表校验。</summary>
    Friend Function 规范六词时间码(输入 As String) As String
        If 输入 Is Nothing Then Return Nothing
        If 输入.Length >= 256 Then Return Nothing
        Dim 词列表 As New List(Of String)
        Dim 当前 As New System.Text.StringBuilder()
        For Each 字符 In 输入
            Select Case 字符
                Case " "c, vbTab, vbCr, vbLf
                    If 当前.Length > 0 Then
                        词列表.Add(当前.ToString())
                        当前.Clear()
                    End If
                Case Else
                    Dim 小写 = Char.ToLowerInvariant(字符)
                    If Not ((小写 >= "a"c AndAlso 小写 <= "z"c) OrElse 小写 = "-"c) Then Return Nothing
                    当前.Append(小写)
            End Select
        Next
        If 当前.Length > 0 Then 词列表.Add(当前.ToString())
        If 词列表.Count <> 6 Then Return Nothing
        Return String.Join(" ", 词列表)
    End Function

    Friend Function 提交解锁码(码 As String, ByRef 详情 As String,
                              Optional 目录覆盖 As String = Nothing) As 解锁结果
        详情 = Nothing
        Dim 原因 As String = Nothing
        Dim 中性 = 尝试装载中性模块(原因, 目录覆盖)
        If 中性 Is Nothing Then
            详情 = "外部模块未装载，无法提交解锁码"
            Return 解锁结果.无法提交
        End If
        Dim 保留实例 As Boolean = False
        Try
            Select Case 中性.提交解锁码(码, 详情)
                Case 外部解锁结果.已接受
                    Return 解锁结果.已接受
                Case 外部解锁结果.已接受未落盘
                    保留实例 = True
                    SyncLock 中性保留锁
                        保留的中性模块.Add(中性)
                    End SyncLock
                    Return 解锁结果.已接受未落盘
                Case 外部解锁结果.无法提交
                    Return 解锁结果.无法提交
                Case Else
                    Return 解锁结果.被拒
            End Select
        Finally
            If Not 保留实例 Then 中性.Dispose()
        End Try
    End Function

    Friend Function 取状态文本(用途 As 外部授权文本用途, Optional 目录覆盖 As String = Nothing) As String
        Dim 原因 As String = Nothing
        Dim 中性 = 尝试装载中性模块(原因, 目录覆盖)
        If 中性 Is Nothing Then Return String.Empty
        Try
            Return 中性.授权文本(用途, 目录覆盖)
        Finally
            中性.Dispose()
        End Try
    End Function

    ''' <summary>装载外部模块并返回可用于提示的失败原因。</summary>
    Friend Function 尝试装载中性模块(ByRef 原因 As String,
                                      Optional 目录覆盖 As String = Nothing) As NeutralExternalModule
        原因 = Nothing
        For Each 候选 In 中性候选路径(目录覆盖)
            Dim 句柄 As IntPtr = IntPtr.Zero
            Try
                句柄 = LoadLibraryExW(候选, IntPtr.Zero, 改变搜索路径旗标)
                If 句柄 = IntPtr.Zero Then
                    ' 取 Win32 错误码区分：126=找不到 DLL/依赖、193=位数错配、5=拒绝访问。
                    原因 = 候选 & " LoadLibrary 失败(Win32 " & Marshal.GetLastPInvokeError().ToString() & ")"
                    Continue For
                End If
                Dim 入口 = GetProcAddress(句柄, 中性入口名)
                If 入口 = IntPtr.Zero Then
                    原因 = 候选 & " 不含 " & 中性入口名
                    Continue For
                End If
                Dim 取Api = CType(Marshal.GetDelegateForFunctionPointer(入口, GetType(取外部模块Api原型)), 取外部模块Api原型)
                Dim api As New 外部模块Api With {
                    .大小 = CUInt(Marshal.SizeOf(Of 外部模块Api)()),
                    .版本 = 0UI
                }
                If 取Api.Invoke(中性Abi版本, api) <> 0 Then
                    原因 = 候选 & " 的 " & 中性入口名 & " 拒绝 ABI " & 中性Abi版本.ToString()
                    Continue For
                End If
                If api.大小 < CUInt(Marshal.SizeOf(Of 外部模块Api)()) OrElse api.版本 <> 中性Abi版本 OrElse
                   api.上下文 = IntPtr.Zero OrElse api.取描述符 = IntPtr.Zero OrElse api.取能力 = IntPtr.Zero Then
                    原因 = 候选 & " 的模块 Api 不合格"
                    Continue For
                End If

                Dim 取描述符 = CType(Marshal.GetDelegateForFunctionPointer(api.取描述符, GetType(取外部描述符原型)), 取外部描述符原型)
                Dim 原生 As New 外部模块描述符原生 With {
                    .大小 = CUInt(Marshal.SizeOf(Of 外部模块描述符原生)()),
                    .版本 = 0UI
                }
                If 取描述符.Invoke(api.上下文, 原生) <> 0 Then
                    原因 = 候选 & " 的 getDescriptor 失败"
                    Continue For
                End If
                If 原生.大小 < CUInt(Marshal.SizeOf(Of 外部模块描述符原生)()) OrElse 原生.版本 <> 1UI Then
                    原因 = 候选 & " 的 descriptor 尺寸/版本不合格"
                    Continue For
                End If
                Dim 描述符 As New 外部模块描述符 With {
                    .大小 = 原生.大小,
                    .版本 = 原生.版本,
                    .Id = If(原生.Id = IntPtr.Zero, "", Marshal.PtrToStringUTF8(原生.Id)),
                    .显示名称 = If(原生.显示名称 = IntPtr.Zero, "", Marshal.PtrToStringUTF8(原生.显示名称)),
                    .能力 = 原生.能力,
                    .需求 = 原生.需求,
                    .标志 = 原生.标志
                }
                Dim 模块 = New NeutralExternalModule(句柄, api, 描述符)
                ' 句柄所有权移交给实例；成功返回后不再走 Finally 的释放。
                句柄 = IntPtr.Zero
                Return 模块
            Catch ex As Exception
                原因 = "中性模块装载异常 " & ex.GetType().Name & ": " & ex.Message
            Finally
                If 句柄 <> IntPtr.Zero Then FreeLibrary(句柄)
            End Try
        Next
        If String.IsNullOrEmpty(原因) Then 原因 = "未找到中性外部模块"
        Return Nothing
    End Function

    Private Iterator Function 中性候选路径(目录覆盖 As String) As IEnumerable(Of String)
        Dim 已见 As New HashSet(Of String)(StringComparer.OrdinalIgnoreCase)
        Dim 文件名 As String = Nothing
        If 允许测试模块覆盖 Then
            文件名 = Environment.GetEnvironmentVariable(模块文件名环境变量)
        End If
        Dim 按名查找 = Not String.IsNullOrWhiteSpace(文件名)
        If 按名查找 AndAlso Not 文件名.EndsWith(".dll", StringComparison.OrdinalIgnoreCase) Then 文件名 &= ".dll"

        Dim 程序目录 As New List(Of String)
        添加目录(程序目录, IO.Path.GetDirectoryName(Environment.ProcessPath))
        添加目录(程序目录, AppContext.BaseDirectory)
        Dim 专用目录 As New List(Of String)
        添加目录(专用目录, 目录覆盖)
        If 允许测试模块覆盖 Then
            添加目录(专用目录, Environment.GetEnvironmentVariable(模块目录环境变量))
        End If
        For Each 目录 In 程序目录
            添加目录(专用目录, IO.Path.Combine(目录, "Modules"))
        Next

        ' 程序目录优先：发布时同目录的模块必须压过 Modules 里可能残留的旧副本。
        ' 先搜索程序目录，再搜索显式目录和 Modules。
        For Each 目录 In 程序目录.Concat(专用目录).Distinct(StringComparer.OrdinalIgnoreCase)
            If 按名查找 Then
                Dim 完整 = 尝试完整路径(目录, 文件名)
                If 完整 IsNot Nothing AndAlso 已见.Add(完整) Then Yield 完整
                Continue For
            End If
            If Not IO.Directory.Exists(目录) Then Continue For
            Dim 文件列表 As String()
            Try
                文件列表 = IO.Directory.GetFiles(目录, "*.dll", IO.SearchOption.TopDirectoryOnly)
            Catch
                Continue For
            End Try
            For Each 文件 In 文件列表
                Dim 候选文件名 = IO.Path.GetFileName(文件)
                ' Production accepts exactly one published module name. The
                ' old .Test.dll / ExternalModule pattern still let any dropped
                ' DLL in the application directory become a module; tests opt
                ' into their temporary names through 允许测试模块覆盖.
                If Not 允许测试模块覆盖 AndAlso Not 生产模块文件名匹配(候选文件名) Then
                    Continue For
                End If
                Dim 完整 = 尝试完整路径(目录, 候选文件名)
                If 完整 IsNot Nothing AndAlso 已见.Add(完整) Then Yield 完整
            Next
        Next
    End Function

    Private Sub 添加目录(列表 As List(Of String), 目录 As String)
        If String.IsNullOrWhiteSpace(目录) Then Return
        Try
            列表.Add(IO.Path.GetFullPath(目录))
        Catch
        End Try
    End Sub

    Private Function 尝试完整路径(目录 As String, 文件名 As String) As String
        Try
            Dim 完整 = IO.Path.GetFullPath(IO.Path.Combine(目录, 文件名))
            If IO.File.Exists(完整) Then Return 完整
        Catch
        End Try
        Return Nothing
    End Function
End Module
