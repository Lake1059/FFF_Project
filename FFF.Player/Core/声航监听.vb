Option Strict On
Imports System.IO
Imports System.Runtime.InteropServices
Imports System.Text.Json

' 对应 FFF.Player.Monitor.h v1。掩码按交错 PCM 槽位，不是 Windows 扬声器位或场景元素 ID。
<StructLayout(LayoutKind.Sequential, Pack:=4)>
Friend Structure 声航监听快照
    Public size, version, generation, requestId As UInteger
    Public route, channels, sampleRate, channelMask, target As UInteger
    Public mode, soloMask, muteMask As UInteger
    Public dimDb As Single
    Public cut, testing, running, subscribed, sequence As UInteger
    Public programmeChannels, programmeRate As UInteger
    Public momentary, shortTerm, integrated, rangeLu, maxTruePeak As Single
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=24)> Public peak As Single()
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=24)> Public rms As Single()
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=24)> Public hold As Single()
    Public clips, endpointKeyLo, endpointKeyHi, appliedRequest, testAllowed As UInteger

    Friend ReadOnly Property 可监听 As Boolean
        Get
            Return route = 1UI AndAlso channels >= 1UI AndAlso channels <= 24UI
        End Get
    End Property

    Friend ReadOnly Property 设备键 As String
        Get
            If (endpointKeyHi Or endpointKeyLo) = 0UI Then Return ""
            Return $"{endpointKeyHi:X8}{endpointKeyLo:X8}"
        End Get
    End Property

    Friend ReadOnly Property 摘要 As String
        Get
            If route = 2UI Then Return "编码直通 · 监听不可用"
            If route = 3UI Then Return "不支持的 PCM 格式"
            If Not 可监听 Then Return "监听离线"
            Dim 项 As New List(Of String)
            If cut <> 0UI Then 项.Add("CUT")
            If testing <> 0UI Then 项.Add("测试中")
            If dimDb < 0 Then 项.Add($"DIM {dimDb:0.#} dB")
            If mode <> 0UI Then 项.Add(声航监听.模式名(mode))
            If soloMask <> 0UI Then 项.Add("独听")
            If muteMask <> 0UI Then 项.Add("静音")
            If 项.Count = 0 Then 项.Add("正常监听")
            If requestId <> appliedRequest Then 项.Add("待输出")
            Return String.Join(" · ", 项)
        End Get
    End Property
End Structure

<StructLayout(LayoutKind.Sequential, Pack:=4)>
Friend Structure 声航监听旁路状态
    Public size, version, generation, requestId, appliedRequest, bypassed, effectiveBypassed, reserved As UInteger
End Structure

<Flags>
Friend Enum 声航区间标志 As UInteger
    缺口 = 1UI
    基线 = 2UI
    无新增 = 4UI
End Enum

' 每个仪表实例独立持有水位；状态/控制读取不会改变此水位。
' 游标是原生端的不透明令牌：只原样回传或清零，不与快照 sequence 比较。
Friend NotInheritable Class 声航区间读取器
    Private 播放器 As IntPtr
    Private 代 As UInteger
    Private 游标 As ULong
    Private 段 As UInteger
    Private 已有样本 As Boolean

    Friend ReadOnly Property 本段有样本 As Boolean
        Get
            Return 已有样本
        End Get
    End Property

    Friend Sub 清除()
        播放器 = IntPtr.Zero
        代 = 0UI
        游标 = 0UL
        段 = 0UI
        已有样本 = False
    End Sub

    Friend Function 读取(player As IntPtr, generation As UInteger, ByRef s As 声航监听快照,
                       ByRef flags As 声航区间标志) As Boolean
        If 播放器 <> player OrElse 代 <> generation Then 清除()
        播放器 = player
        代 = generation
        Dim 新游标 = 游标
        Dim 新段 = 段
        If Not 声航监听.读取区间(player, 新游标, 新段, s, flags) Then Return False
        If s.generation <> generation Then
            清除()
            s = Nothing
            flags = 声航区间标志.缺口 Or 声航区间标志.无新增
            Return False
        End If
        游标 = 新游标
        段 = 新段
        If (flags And 声航区间标志.基线) <> 0 Then 已有样本 = False
        If 声航监听.有区间峰(s, flags) Then 已有样本 = True
        Return True
    End Function
End Class

' 令牌只保存身份用于比对；撤销时仍须由控制器借用当前的有效句柄。
Friend NotInheritable Class 声航按住独听
    Friend 播放器 As IntPtr
    Friend 代, 请求号, 原独听, 原静音, 按住掩码 As UInteger
    Friend 活动 As Boolean

    Friend Function 仍拥有(player As IntPtr, s As 声航监听快照) As Boolean
        Return 活动 AndAlso player = 播放器 AndAlso s.generation = 代 AndAlso s.可监听 AndAlso
            s.requestId = 请求号 AndAlso s.soloMask = 按住掩码 AndAlso s.muteMask = 原静音
    End Function
End Class

' 由播放器 UI 线程调用。句柄只在调用期间借用，订阅寿命由声航窗口（不是选项页）管理。
Friend Module 声航监听
    <StructLayout(LayoutKind.Sequential, Pack:=4)>
    Private Structure 监听命令
        Public size, version, generation, requestId As UInteger
        Public action, value, mode, soloMask, muteMask As UInteger
        Public dimDb As Single
    End Structure

    <DllImport(播放器原生接口.动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Private Function FFF3FP_GetMonitorSnapshot(player As IntPtr, <[In], Out> ByRef snapshot As 声航监听快照) As Integer
    End Function

    <DllImport(播放器原生接口.动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Private Function FFF3FP_GetMonitorSnapshotSince(player As IntPtr, <[In], Out> ByRef cursor As ULong,
                                                 <[In], Out> ByRef segment As UInteger,
                                                 <[In], Out> ByRef snapshot As 声航监听快照,
                                                 <Out> ByRef flags As UInteger) As Integer
    End Function

    <DllImport(播放器原生接口.动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Private Function FFF3FP_ApplyMonitorCommand(player As IntPtr, ByRef command As 监听命令) As Integer
    End Function

    <DllImport(播放器原生接口.动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Private Function FFF3FP_GetMonitorBypassState(player As IntPtr, <[In], Out> ByRef state As 声航监听旁路状态) As Integer
    End Function

    Private ReadOnly 可用 As New Lazy(Of Boolean)(AddressOf 检查接口)
    Private ReadOnly 旁路可用 As New Lazy(Of Boolean)(AddressOf 检查旁路接口)
    Private ReadOnly 区间可用 As New Lazy(Of Boolean)(AddressOf 检查区间接口)
    Private ReadOnly 按住会话 As New Dictionary(Of IntPtr, 声航按住独听)()
    Private 请求 As UInteger
    Private ReadOnly 模式表 As String() = {"正常", "左声道", "右声道", "中 Mid", "侧 Side", "左右互换", "单声道"}

    Private Function 检查接口() As Boolean
        If Marshal.SizeOf(Of 声航监听快照)() <> 408 OrElse Marshal.SizeOf(Of 监听命令)() <> 40 Then Return False
        Dim 库, 地址 As IntPtr
        If Not NativeLibrary.TryLoad(播放器原生接口.动态库名称, GetType(声航监听).Assembly, Nothing, 库) Then Return False
        Try
            Return NativeLibrary.TryGetExport(库, NameOf(FFF3FP_GetMonitorSnapshot), 地址) AndAlso
                   NativeLibrary.TryGetExport(库, NameOf(FFF3FP_ApplyMonitorCommand), 地址)
        Finally
            NativeLibrary.Free(库)
        End Try
    End Function

    Private Function 检查旁路接口() As Boolean
        If Not 可用.Value OrElse Marshal.SizeOf(Of 声航监听旁路状态)() <> 32 Then Return False
        Dim 库, 地址 As IntPtr
        If Not NativeLibrary.TryLoad(播放器原生接口.动态库名称, GetType(声航监听).Assembly, Nothing, 库) Then Return False
        Try
            Return NativeLibrary.TryGetExport(库, NameOf(FFF3FP_GetMonitorBypassState), 地址)
        Finally
            NativeLibrary.Free(库)
        End Try
    End Function

    Friend Function 读取旁路(player As IntPtr, ByRef s As 声航监听旁路状态) As Boolean
        s = Nothing
        If player = IntPtr.Zero OrElse Not 旁路可用.Value Then Return False
        Dim 数据 As New 声航监听旁路状态 With {.size = 32UI, .version = 1UI}
        If FFF3FP_GetMonitorBypassState(player, 数据) <> 0 OrElse 数据.size <> 32UI OrElse 数据.version <> 1UI Then Return False
        s = 数据
        Return True
    End Function

    Friend Function 切换旁路(player As IntPtr) As Boolean
        Dim s As New 声航监听快照
        Dim b As New 声航监听旁路状态
        If Not 读取(player, s) OrElse Not 读取旁路(player, b) OrElse s.generation <> b.generation Then Return False
        If Not 结束按住独听(player) OrElse Not 读取(player, s) OrElse s.generation <> b.generation Then Return False
        Return 发送(player, s, 7UI, If(b.bypassed = 0UI, 1UI, 0UI))
    End Function

    Friend Function 模式名(mode As UInteger) As String
        Return If(mode <= 6UI, 模式表(CInt(mode)), "未知模式")
    End Function

    Friend ReadOnly Property 支持区间 As Boolean
        Get
            Return 区间可用.Value
        End Get
    End Property

    Private Function 检查区间接口() As Boolean
        If Not 可用.Value Then Return False
        Dim 库 As IntPtr
        If Not NativeLibrary.TryLoad(播放器原生接口.动态库名称, GetType(声航监听).Assembly, Nothing, 库) Then Return False
        Try
            Dim 地址 As IntPtr
            Return NativeLibrary.TryGetExport(库, NameOf(FFF3FP_GetMonitorSnapshotSince), 地址)
        Finally
            NativeLibrary.Free(库)
        End Try
    End Function

    Friend Function 读取区间(player As IntPtr, ByRef cursor As ULong, ByRef segment As UInteger,
                         ByRef s As 声航监听快照, ByRef flags As 声航区间标志) As Boolean
        s = Nothing
        flags = 声航区间标志.无新增
        If player = IntPtr.Zero OrElse Not 区间可用.Value Then Return False
        Dim 新快照 As New 声航监听快照 With {.size = 408UI, .version = 1UI,
            .peak = New Single(23) {}, .rms = New Single(23) {}, .hold = New Single(23) {}}
        Dim 新游标 = cursor
        Dim 新段 = segment
        Dim 新标志 As UInteger
        Try
            Dim result = FFF3FP_GetMonitorSnapshotSince(player, 新游标, 新段, 新快照, 新标志)
            flags = CType(新标志, 声航区间标志)
            If result <> 0 OrElse 新快照.version <> 1UI OrElse 新快照.size <> 408UI OrElse 新快照.channels > 24UI Then
                flags = flags Or 声航区间标志.无新增
                Return False
            End If
            cursor = 新游标
            segment = 新段
            s = 新快照
            Return True
        Catch ex As Exception When TypeOf ex Is EntryPointNotFoundException OrElse TypeOf ex Is DllNotFoundException OrElse TypeOf ex Is BadImageFormatException
            Return False
        End Try
    End Function

    Friend Function 有区间峰(s As 声航监听快照, flags As 声航区间标志) As Boolean
        If (flags And 声航区间标志.无新增) <> 0 OrElse s.subscribed = 0UI OrElse Not s.可监听 OrElse s.peak Is Nothing Then Return False
        For i = 0 To Math.Min(CInt(s.channels), s.peak.Length) - 1
            If Single.IsFinite(s.peak(i)) AndAlso s.peak(i) >= 0.0F Then Return True
        Next
        Return False
    End Function

    Friend Function 区间说明(flags As 声航区间标志) As String
        Dim 说明 As New List(Of String)()
        If (flags And 声航区间标志.基线) <> 0 Then 说明.Add("基线 · 最新成功块")
        If (flags And 声航区间标志.缺口) <> 0 Then 说明.Add("区间有缺口")
        If (flags And 声航区间标志.无新增) <> 0 Then 说明.Add("无新增样本")
        Return String.Join(" · ", 说明)
    End Function

    Friend Function 读取(player As IntPtr, ByRef s As 声航监听快照) As Boolean
        s = Nothing
        If player = IntPtr.Zero OrElse Not 可用.Value Then Return False
        Dim 数据 As New 声航监听快照 With {.size = 408UI, .version = 1UI,
            .peak = New Single(23) {}, .rms = New Single(23) {}, .hold = New Single(23) {}}
        If FFF3FP_GetMonitorSnapshot(player, 数据) <> 0 OrElse 数据.version <> 1UI OrElse 数据.size <> 408UI Then Return False
        s = 数据
        Return True
    End Function

    Private Function 发送(player As IntPtr, s As 声航监听快照, action As UInteger, Optional value As UInteger = 0UI) As Boolean
        If action <> 3UI AndAlso Not s.可监听 Then Return False
        ' 同一 UI 线程串行发号；订阅与归零也必须占用请求号，不能只看音频端回执。
        请求 = Math.Max(请求, s.requestId)
        If 请求 = UInteger.MaxValue Then Return False
        请求 += 1UI
        Dim c As New 监听命令 With {.size = 40UI, .version = 1UI, .generation = s.generation,
            .requestId = 请求, .action = action, .value = value}
        If action = 1UI Then
            If s.mode > 6UI OrElse (s.mode >= 1UI AndAlso s.mode <= 5UI AndAlso s.channels <> 2UI) Then Return False
            c.mode = s.mode
            c.soloMask = s.soloMask
            c.muteMask = s.muteMask
            c.dimDb = s.dimDb
        End If
        If FFF3FP_ApplyMonitorCommand(player, c) <> 0 Then Return False
        Dim 按住 As 声航按住独听 = Nothing
        If 按住会话.TryGetValue(player, 按住) Then
            If action <> 5UI AndAlso 按住.仍拥有(player, s) Then
                ' DIM、模式、CUT、测量等新命令保留自己的值，撤销时只恢复仍由本令牌拥有的掩码。
                按住.请求号 = c.requestId
            Else
                按住.活动 = False
                按住会话.Remove(player)
            End If
        End If
        Return True
    End Function

    Friend Function 开始按住独听(player As IntPtr, 代 As UInteger, 槽 As Integer) As 声航按住独听
        If Not 结束按住独听(player) Then Return Nothing
        Dim s As New 声航监听快照
        If Not 读取(player, s) OrElse s.generation <> 代 OrElse Not s.可监听 OrElse 槽 < 0 OrElse 槽 >= CInt(s.channels) Then Return Nothing
        Dim 按住 As New 声航按住独听 With {.播放器 = player, .代 = 代, .原独听 = s.soloMask,
            .原静音 = s.muteMask, .按住掩码 = 1UI << 槽}
        s.soloMask = 按住.按住掩码 ' Mute 始终优先，不借独听解除主动静音。
        If Not 发送(player, s, 1UI) Then Return Nothing
        按住.请求号 = 请求
        按住.活动 = True
        按住会话(player) = 按住
        Return 按住
    End Function

    Friend Function 校验按住独听(player As IntPtr, s As 声航监听快照, 按住 As 声航按住独听) As Boolean
        If 按住 Is Nothing OrElse Not 按住.活动 Then Return False
        If 按住.仍拥有(player, s) Then Return True
        放弃按住独听(按住)
        Return False
    End Function

    Friend Sub 放弃按住独听(按住 As 声航按住独听)
        If 按住 Is Nothing Then Return
        按住.活动 = False
        Dim 当前 As 声航按住独听 = Nothing
        If 按住会话.TryGetValue(按住.播放器, 当前) AndAlso 当前 Is 按住 Then 按住会话.Remove(按住.播放器)
    End Sub

    Friend Function 结束按住独听(player As IntPtr, Optional 按住 As 声航按住独听 = Nothing) As Boolean
        If 按住 Is Nothing AndAlso Not 按住会话.TryGetValue(player, 按住) Then Return True
        If Not 按住.活动 Then Return True
        Dim s As New 声航监听快照
        If player <> 按住.播放器 OrElse Not 读取(player, s) Then
            放弃按住独听(按住)
            Return True
        End If
        If Not 校验按住独听(player, s, 按住) Then Return True ' 换代或较新的外来命令拥有状态。
        s.soloMask = 按住.原独听
        s.muteMask = 按住.原静音
        If Not 发送(player, s, 1UI) Then Return False
        放弃按住独听(按住)
        Return True
    End Function

    Friend Function 允许测试(player As IntPtr) As Boolean
        Dim s As New 声航监听快照
        If Not 读取(player, s) OrElse Not s.可监听 OrElse s.target <> 1UI OrElse s.testAllowed = 0UI Then Return False
        Dim b As New 声航监听旁路状态
        Return Not 读取旁路(player, b) OrElse (b.generation = s.generation AndAlso b.bypassed = 0UI)
    End Function

    Friend Function 订阅(player As IntPtr, 开启 As Boolean) As Boolean
        Dim s As New 声航监听快照
        If Not 读取(player, s) Then Return False
        Return (s.subscribed <> 0UI) = 开启 OrElse 发送(player, s, 3UI, If(开启, 1UI, 0UI))
    End Function

    Friend Function 切换CUT(player As IntPtr) As Boolean
        Dim s As New 声航监听快照
        Return 读取(player, s) AndAlso 发送(player, s, 6UI, If(s.cut = 0UI, 1UI, 0UI))
    End Function

    Friend Function 清除试听(player As IntPtr) As Boolean
        Dim s As New 声航监听快照
        Return 读取(player, s) AndAlso 发送(player, s, 5UI) ' 原生保留 CUT。
    End Function

    Friend Function 重置测量(player As IntPtr) As Boolean
        Dim s As New 声航监听快照
        Return 读取(player, s) AndAlso 发送(player, s, 2UI)
    End Function

    Friend Function 切换DIM(player As IntPtr) As Boolean
        Dim s As New 声航监听快照
        If Not 读取(player, s) OrElse Not s.可监听 Then Return False
        s.dimDb = If(s.dimDb < 0, 0.0F, 取偏好(s).衰减)
        Return 发送(player, s, 1UI)
    End Function

    Friend Function 选择模式(player As IntPtr, 代 As UInteger, mode As UInteger) As Boolean
        Dim s As New 声航监听快照
        If Not 读取(player, s) OrElse s.generation <> 代 Then Return False
        s.mode = mode
        Return 发送(player, s, 1UI)
    End Function

    Friend Function 切换声道(player As IntPtr, 代 As UInteger, 槽 As Integer, 独听 As Boolean) As Boolean
        If Not 结束按住独听(player) Then Return False
        Dim s As New 声航监听快照
        If Not 读取(player, s) OrElse s.generation <> 代 OrElse Not s.可监听 OrElse 槽 < 0 OrElse 槽 >= CInt(s.channels) Then Return False
        Dim 位 = 1UI << 槽
        If 独听 Then
            s.soloMask = s.soloMask Xor 位
        Else
            s.muteMask = s.muteMask Xor 位
        End If
        Return 发送(player, s, 1UI)
    End Function

    Friend Function 清除独听(player As IntPtr) As Boolean
        If Not 结束按住独听(player) Then Return False
        Dim s As New 声航监听快照
        If Not 读取(player, s) Then Return False
        s.soloMask = 0UI
        Return 发送(player, s, 1UI)
    End Function

    Friend Function 切换Mono(player As IntPtr) As Boolean
        Dim s As New 声航监听快照
        If Not 读取(player, s) Then Return False
        s.mode = If(s.mode = 6UI, 0UI, 6UI)
        Return 发送(player, s, 1UI)
    End Function

    ' 数字 REF 和 DIM 档位按端点键保存；绝不自动升音量或启用试听、CUT、测试。
    Private NotInheritable Class 设备偏好
        Public Property 目标 As UInteger
        Public Property 衰减 As Single = -20.0F
        Public Property 参考音量 As Single?
    End Class
    Private ReadOnly 偏好路径 As String = Path.Combine(程序目录, "FFF.Player.Monitor.json")
    Private ReadOnly 偏好 As New Lazy(Of Dictionary(Of String, 设备偏好))(AddressOf 加载)
    Private 已恢复 As (播放器 As IntPtr, 代 As UInteger, 设备 As String)
    Private 临时偏好 As New 设备偏好()

    Private Function 加载() As Dictionary(Of String, 设备偏好)
        Try
            If File.Exists(偏好路径) Then
                Dim 表 = JsonSerializer.Deserialize(Of Dictionary(Of String, 设备偏好))(File.ReadAllText(偏好路径))
                If 表 IsNot Nothing Then Return 表
            End If
        Catch ex As Exception When TypeOf ex Is JsonException OrElse TypeOf ex Is IOException OrElse TypeOf ex Is UnauthorizedAccessException
            Debug.WriteLine(ex.Message)
        End Try
        Return New Dictionary(Of String, 设备偏好)()
    End Function

    Private Function 取偏好(s As 声航监听快照) As 设备偏好
        Dim 键 = s.设备键
        If 键 = "" Then Return 临时偏好
        Dim p As 设备偏好 = Nothing
        If Not 偏好.Value.TryGetValue(键, p) OrElse p Is Nothing OrElse p.目标 > 2UI OrElse Not Single.IsFinite(p.衰减) OrElse p.衰减 < -60 OrElse p.衰减 >= 0 Then
            p = New 设备偏好()
            偏好.Value(键) = p
        End If
        If p.参考音量.HasValue AndAlso (Not Single.IsFinite(p.参考音量.Value) OrElse p.参考音量.Value < 0 OrElse p.参考音量.Value > 1) Then p.参考音量 = Nothing
        Return p
    End Function

    Friend Function 读取REF(s As 声航监听快照, ByRef 音量 As Single) As Boolean
        音量 = Single.NaN
        If Not s.可监听 OrElse s.设备键 = "" Then Return False
        Dim 参考 = 取偏好(s).参考音量
        If Not 参考.HasValue Then Return False
        音量 = 参考.Value
        Return True
    End Function

    Friend Function 保存REF(player As IntPtr, 代 As UInteger, 音量 As Single) As Boolean
        Dim s As New 声航监听快照
        If Not Single.IsFinite(音量) OrElse 音量 < 0 OrElse 音量 > 1 OrElse Not 读取(player, s) OrElse
            Not s.可监听 OrElse s.generation <> 代 OrElse s.设备键 = "" Then Return False
        Dim p = 取偏好(s)
        Dim 旧值 = p.参考音量
        p.参考音量 = 音量
        If 保存(s) Then Return True
        p.参考音量 = 旧值
        Return False
    End Function

    Friend Function REF召回目标(当前 As Single, 参考 As Single) As Single
        If Not Single.IsFinite(当前) OrElse Not Single.IsFinite(参考) OrElse 当前 < 0 OrElse 当前 > 1 OrElse 参考 < 0 OrElse 参考 > 1 Then Return Single.NaN
        If 参考 <= 当前 Then Return 参考
        ' 零没有有限的 dB 比值，第一次仅从 −60 dB 数字低值起；之后每次最多 +6 dB。
        Return Math.Min(参考, If(当前 = 0, 0.001F, 当前 * CSng(Math.Pow(10.0R, 6.0R / 20.0R))))
    End Function

    Private Function 保存(s As 声航监听快照) As Boolean
        If s.设备键 = "" Then Return False
        Try
            Dim 暂存 = 偏好路径 & ".tmp"
            File.WriteAllText(暂存, JsonSerializer.Serialize(偏好.Value))
            File.Move(暂存, 偏好路径, True)
            Return True
        Catch ex As Exception When TypeOf ex Is IOException OrElse TypeOf ex Is UnauthorizedAccessException
            Debug.WriteLine(ex.Message)
            Return False
        End Try
    End Function

    Friend Function 恢复偏好(player As IntPtr) As Boolean
        Dim s As New 声航监听快照
        If Not 读取(player, s) OrElse Not s.可监听 Then
            已恢复 = Nothing
            Return False
        End If
        Dim 标识 = (player, s.generation, s.设备键)
        If 已恢复.Equals(标识) Then Return True
        临时偏好 = New 设备偏好()
        Dim 目标 = 取偏好(s).目标
        If s.target = 0UI AndAlso 目标 <> 0UI AndAlso (目标 <> 2UI OrElse s.channels = 2UI) Then
            ' value 3 = 恢复音箱，但不确认本代的物理接线。
            If Not 发送(player, s, 4UI, If(目标 = 1UI, 3UI, 2UI)) Then Return False
        End If
        已恢复 = 标识
        Return True
    End Function

    Friend Function 设定目标(player As IntPtr, 代 As UInteger, 目标 As UInteger, ByRef 已保存 As Boolean) As Boolean
        Dim s As New 声航监听快照
        If 目标 > 2UI OrElse Not 读取(player, s) OrElse s.generation <> 代 OrElse
            (目标 = 2UI AndAlso s.channels <> 2UI) OrElse Not 发送(player, s, 4UI, 目标) Then Return False
        取偏好(s).目标 = 目标
        已保存 = 保存(s)
        Return True
    End Function

    Friend Function DIM档位(s As 声航监听快照) As Single
        Return 取偏好(s).衰减
    End Function

    Friend Function 设定DIM(player As IntPtr, 代 As UInteger, 衰减 As Single, ByRef 已保存 As Boolean) As Boolean
        Dim s As New 声航监听快照
        If Not Single.IsFinite(衰减) OrElse 衰减 < -60 OrElse 衰减 >= 0 OrElse Not 读取(player, s) OrElse Not s.可监听 OrElse s.generation <> 代 Then Return False
        If s.dimDb < 0 Then
            s.dimDb = 衰减
            If Not 发送(player, s, 1UI) Then Return False
        End If
        取偏好(s).衰减 = 衰减
        已保存 = 保存(s)
        Return True
    End Function
End Module
