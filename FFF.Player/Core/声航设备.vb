Option Strict On
Imports System.IO
Imports System.Runtime.InteropServices
Imports System.Text.Json

' MonitorProcessing v1：数组/掩码均按当前物理 PCM 槽位，不能使用场景元素 ID。
<StructLayout(LayoutKind.Sequential, Pack:=4)>
Friend Structure 声航设备原生分支
    Public matrixEnabled, layoutConfirmed, smallMask, subwooferMask As UInteger
    Public lfeInputMask, subwooferMuteMask, firEnabled, firDelayFrames As UInteger
    Public crossoverHz, redirectedGainDb, lfeGainDb As Single
    Public polarityMask As UInteger
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=576)> Public matrix As Single()
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=24)> Public trimDb As Single()
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=24)> Public delayMs As Single()
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=1024)> Public firPath As UShort()
End Structure

<StructLayout(LayoutKind.Sequential, Pack:=4)>
Friend Structure 声航设备原生配置
    Public size, version, generation, requestId As UInteger
    Public enabled, selectedBranch, fadeFrames, minimumMatchFrames As UInteger
    Public headroomDb As Single
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=3)> Public reserved As UInteger()
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=2)> Public branch As 声航设备原生分支()
End Structure

' processedFrames 必须位于104；用Pack8匹配C++的uint64对齐。
<StructLayout(LayoutKind.Sequential, Pack:=8)>
Friend Structure 声航设备快照
    Public size, version, generation, requestId As UInteger
    Public appliedRequest, enabled, channels, sampleRate As UInteger
    Public channelMask, selectedBranch, targetBranch, transitioning As UInteger
    Public matchState, invalidReason, segment, warmed As UInteger
    Public commonLatencyFrames As UInteger
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=2)> Public branchLatencyFrames As UInteger()
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=2)> Public alignmentFrames As UInteger()
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=2)> Public relativeDelayFrames As UInteger()
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=2)> Public firTaps As UInteger()
    Public warmupRemainingFrames As UInteger
    Public processedFrames, measuredFrames, matchStartFrame, matchEndFrame, appliedFrame As ULong
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=2)> Public matchGainDb As Single()
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=2)> Public rmsDb As Single()
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=2)> Public peakDb As Single()
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=2)> Public headroomDb As Single()
    Public overloadMask, sequence, preparingRequest, failedRequest As UInteger
End Structure

<StructLayout(LayoutKind.Sequential, Pack:=4)>
Friend Structure 声航设备命令
    Public size, version, generation, requestId, action, value As UInteger
End Structure

' MonitorAcoustics v1：配置2096/快照320，路径UTF-16，失败原因UTF-8；保留字段写零。
<StructLayout(LayoutKind.Sequential, Pack:=4)>
Friend Structure 声航声学原生配置
    Public size, version, generation, requestId As UInteger
    Public sofaEnabled As UInteger
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=3)> Public reserved As UInteger()
    Public yawDegrees, pitchDegrees, rollDegrees As Single
    Public reservedRotation As UInteger
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=1024)> Public sofaPath As UShort()
End Structure

<StructLayout(LayoutKind.Sequential, Pack:=4)>
Friend Structure 声航声学快照
    Public size, version, generation, requestId As UInteger
    Public appliedRequest, preparingRequest, failedRequest, sofaRequested As UInteger
    Public sofaReady, sofaActive, sofaReprepareRequired, sampleRate As UInteger
    Public yawDegrees, pitchDegrees, rollDegrees As Single
    Public reserved As UInteger
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=256)> Public reason As Byte()
End Structure

' 全部使用公开属性，System.Text.Json默认即可完整读写；绝不把临时A/B选择写入Profile。
Friend NotInheritable Class 声航设备分支
    Public Property MatrixEnabled As Boolean
    Public Property LayoutConfirmed As Boolean
    Public Property SmallMask As UInteger
    Public Property SubwooferMask As UInteger
    Public Property LfeInputMask As UInteger
    Public Property SubwooferMuteMask As UInteger
    Public Property FirEnabled As Boolean
    Public Property FirDelayFrames As UInteger
    Public Property CrossoverHz As Single = 80.0F
    Public Property RedirectedGainDb As Single
    Public Property LfeGainDb As Single
    Public Property PolarityMask As UInteger
    Public Property Matrix As Single() = 声航设备.单位矩阵()
    Public Property TrimDb As Single() = New Single(23) {}
    Public Property DelayMs As Single() = New Single(23) {}
    Public Property FirPath As String = ""
End Class

Friend NotInheritable Class 声航处理草稿
    Public Property Enabled As Boolean
    Public Property FadeMs As Single = 10.0F
    Public Property MinimumMatchMs As Single = 400.0F
    Public Property HeadroomDb As Single = 1.0F
    Public Property Branches As 声航设备分支() = {New 声航设备分支(), New 声航设备分支()}
End Class

Friend NotInheritable Class 声航声学草稿
    Public Property SofaEnabled As Boolean
    Public Property SofaPath As String = ""
    Public Property Yaw As Single
    Public Property Pitch As Single
    Public Property Roll As Single
End Class

Friend NotInheritable Class 声航设备档案
    Public Property Schema As Integer = 1
    Public Property EndpointKey As String = ""
    Public Property SampleRate As UInteger
    Public Property Channels As UInteger
    Public Property ChannelMask As UInteger
    ' 保存静态配置，不保存启用、A/B选择、匹配、音量、CUT、DIM或测试状态。
    Public Property Branches As 声航设备分支() = {New 声航设备分支(), New 声航设备分支()}
    Public Property FadeMs As Single = 10.0F
    Public Property MinimumMatchMs As Single = 400.0F
    Public Property HeadroomDb As Single = 1.0F
    Public Property Acoustics As New 声航声学草稿()
End Class

Friend Module 声航设备
    <DllImport(播放器原生接口.动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Private Function FFF3FP_GetMonitorProcessingConfig(player As IntPtr, <[In], Out> ByRef config As 声航设备原生配置) As Integer
    End Function
    <DllImport(播放器原生接口.动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Private Function FFF3FP_SetMonitorProcessingConfig(player As IntPtr, ByRef config As 声航设备原生配置) As Integer
    End Function
    <DllImport(播放器原生接口.动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Private Function FFF3FP_GetMonitorProcessingSnapshot(player As IntPtr, <[In], Out> ByRef snapshot As 声航设备快照) As Integer
    End Function
    <DllImport(播放器原生接口.动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Private Function FFF3FP_ApplyMonitorProcessingCommand(player As IntPtr, ByRef command As 声航设备命令) As Integer
    End Function
    <DllImport(播放器原生接口.动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Private Function FFF3FP_GetMonitorAcousticsConfig(player As IntPtr, <[In], Out> ByRef config As 声航声学原生配置) As Integer
    End Function
    <DllImport(播放器原生接口.动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Private Function FFF3FP_SetMonitorAcousticsConfig(player As IntPtr, ByRef config As 声航声学原生配置) As Integer
    End Function
    <DllImport(播放器原生接口.动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Private Function FFF3FP_GetMonitorAcousticsSnapshot(player As IntPtr, <[In], Out> ByRef snapshot As 声航声学快照) As Integer
    End Function

    Private ReadOnly 处理可用 As New Lazy(Of Boolean)(Function() 检查接口(False))
    Private ReadOnly 声学可用 As New Lazy(Of Boolean)(Function() 检查接口(True))
    Private 处理请求, 声学请求 As UInteger
    Private ReadOnly JSON选项 As New JsonSerializerOptions With {.WriteIndented = True}

    Private Function 检查接口(声学 As Boolean) As Boolean
        If Marshal.SizeOf(Of 声航设备原生分支)() <> 4592 OrElse Marshal.SizeOf(Of 声航设备原生配置)() <> 9232 OrElse
           Marshal.SizeOf(Of 声航设备命令)() <> 24 OrElse Marshal.SizeOf(Of 声航设备快照)() <> 192 OrElse
           Marshal.OffsetOf(Of 声航设备快照)(NameOf(声航设备快照.processedFrames)).ToInt32() <> 104 OrElse
           Marshal.SizeOf(Of 声航声学原生配置)() <> 2096 OrElse Marshal.SizeOf(Of 声航声学快照)() <> 320 OrElse
           Marshal.OffsetOf(Of 声航声学原生配置)(NameOf(声航声学原生配置.sofaPath)).ToInt32() <> 48 OrElse
           Marshal.OffsetOf(Of 声航声学快照)(NameOf(声航声学快照.reason)).ToInt32() <> 64 Then Return False
        Dim 库, 地址 As IntPtr
        If Not NativeLibrary.TryLoad(播放器原生接口.动态库名称, GetType(声航设备).Assembly, Nothing, 库) Then Return False
        Try
            Dim 名称 = If(声学,
                New String() {NameOf(FFF3FP_GetMonitorAcousticsConfig), NameOf(FFF3FP_SetMonitorAcousticsConfig), NameOf(FFF3FP_GetMonitorAcousticsSnapshot)},
                New String() {NameOf(FFF3FP_GetMonitorProcessingConfig), NameOf(FFF3FP_SetMonitorProcessingConfig), NameOf(FFF3FP_GetMonitorProcessingSnapshot), NameOf(FFF3FP_ApplyMonitorProcessingCommand)})
            For Each 名 In 名称
                If Not NativeLibrary.TryGetExport(库, 名, 地址) Then Return False
            Next
            Return True
        Finally
            NativeLibrary.Free(库)
        End Try
    End Function

    Friend Function 读取处理快照(player As IntPtr, ByRef s As 声航设备快照) As Boolean
        s = Nothing
        If player = IntPtr.Zero OrElse Not 处理可用.Value Then Return False
        Dim 数据 As New 声航设备快照 With {.size = 192UI, .version = 1UI,
            .branchLatencyFrames = New UInteger(1) {}, .alignmentFrames = New UInteger(1) {},
            .relativeDelayFrames = New UInteger(1) {}, .firTaps = New UInteger(1) {},
            .matchGainDb = New Single(1) {}, .rmsDb = New Single(1) {}, .peakDb = New Single(1) {}, .headroomDb = New Single(1) {}}
        If FFF3FP_GetMonitorProcessingSnapshot(player, 数据) <> 0 OrElse 数据.size <> 192UI OrElse 数据.version <> 1UI Then Return False
        s = 数据
        Return True
    End Function

    Friend Function 读取声学快照(player As IntPtr, ByRef s As 声航声学快照) As Boolean
        s = Nothing
        If player = IntPtr.Zero OrElse Not 声学可用.Value Then Return False
        Dim 数据 As New 声航声学快照 With {.size = 320UI, .version = 1UI, .reason = New Byte(255) {}}
        If FFF3FP_GetMonitorAcousticsSnapshot(player, 数据) <> 0 OrElse 数据.size <> 320UI OrElse 数据.version <> 1UI Then Return False
        s = 数据
        Return True
    End Function

    Friend Function 读取处理配置(player As IntPtr, rate As UInteger, ByRef draft As 声航处理草稿) As Boolean
        If player = IntPtr.Zero OrElse rate = 0UI OrElse Not 处理可用.Value Then Return False
        Dim c As New 声航设备原生配置 With {.size = 9232UI, .version = 1UI, .reserved = New UInteger(2) {},
            .branch = {原生分支(New 声航设备分支()), 原生分支(New 声航设备分支())}}
        If FFF3FP_GetMonitorProcessingConfig(player, c) <> 0 OrElse c.size <> 9232UI OrElse c.version <> 1UI Then Return False
        draft = New 声航处理草稿 With {.Enabled = c.enabled <> 0UI, .HeadroomDb = c.headroomDb,
            .FadeMs = CSng(CDbl(c.fadeFrames) * 1000 / rate), .MinimumMatchMs = CSng(CDbl(c.minimumMatchFrames) * 1000 / rate),
            .Branches = {托管分支(c.branch(0)), 托管分支(c.branch(1))}}
        Return True
    End Function

    Friend Function 读取声学配置(player As IntPtr, ByRef draft As 声航声学草稿) As Boolean
        If player = IntPtr.Zero OrElse Not 声学可用.Value Then Return False
        Dim c As New 声航声学原生配置 With {.size = 2096UI, .version = 1UI, .reserved = New UInteger(2) {}, .sofaPath = New UShort(1023) {}}
        If FFF3FP_GetMonitorAcousticsConfig(player, c) <> 0 OrElse c.size <> 2096UI OrElse c.version <> 1UI Then Return False
        draft = New 声航声学草稿 With {.SofaEnabled = c.sofaEnabled <> 0UI, .SofaPath = 读取文本(c.sofaPath),
            .Yaw = c.yawDegrees, .Pitch = c.pitchDegrees, .Roll = c.rollDegrees}
        Return True
    End Function

    Friend Function 提交处理(player As IntPtr, generation As UInteger, draft As 声航处理草稿, ByRef receipt As UInteger, ByRef message As String) As Boolean
        Dim s As New 声航设备快照, monitor As New 声航监听快照
        If Not 读取处理快照(player, s) OrElse Not 声航监听.读取(player, monitor) OrElse Not monitor.可监听 OrElse
           monitor.generation <> generation OrElse s.generation <> generation Then
            message = "端点已变更或没有可处理的 PCM，请重新读取。"
            Return False
        End If
        Try
            校验处理(draft, monitor.channels, monitor.channelMask)
            If monitor.target = 2UI Then
                For Each b In draft.Branches
                    If b.SmallMask <> 0UI OrElse b.SubwooferMask <> 0UI OrElse b.SubwooferMuteMask <> 0UI OrElse b.LfeInputMask <> 0UI Then
                        Throw New InvalidDataException("耳机路径不能应用物理音箱分频与低音路由；请先清除两分支的低频掩码。")
                    End If
                Next
            End If
            Dim id = 下个请求(处理请求, s.requestId)
            Dim c As New 声航设备原生配置 With {.size = 9232UI, .version = 1UI, .generation = generation, .requestId = id,
                .enabled = If(draft.Enabled, 1UI, 0UI), .selectedBranch = s.targetBranch, .reserved = New UInteger(2) {},
                .fadeFrames = CUInt(Math.Round(CDbl(draft.FadeMs) * monitor.sampleRate / 1000)),
                .minimumMatchFrames = CUInt(Math.Round(CDbl(draft.MinimumMatchMs) * monitor.sampleRate / 1000)),
                .headroomDb = draft.HeadroomDb, .branch = {原生分支(draft.Branches(0)), 原生分支(draft.Branches(1))}}
            Dim rc = FFF3FP_SetMonitorProcessingConfig(player, c)
            If rc <> 0 Then
                message = $"设备处理配置被拒绝（{rc}）；原配置继续保留。"
                Return False
            End If
            receipt = id
            message = $"设备处理请求 #{id} 已排队；等待准备与输出处理回执。"
            Return True
        Catch ex As Exception When TypeOf ex Is ArgumentException OrElse TypeOf ex Is InvalidDataException OrElse TypeOf ex Is OverflowException
            message = ex.Message
            Return False
        End Try
    End Function

    Friend Function 提交声学(player As IntPtr, generation As UInteger, draft As 声航声学草稿, ByRef receipt As UInteger, ByRef message As String) As Boolean
        Dim s As New 声航声学快照, monitor As New 声航监听快照
        If Not 读取声学快照(player, s) OrElse Not 声航监听.读取(player, monitor) OrElse monitor.generation <> generation OrElse s.generation <> generation Then
            message = "声学接口不可用或会话已变更，请重新读取。"
            Return False
        End If
        Try
            校验声学(draft)
            Dim id = 下个请求(声学请求, s.requestId)
            Dim c As New 声航声学原生配置 With {.size = 2096UI, .version = 1UI, .generation = generation, .requestId = id,
                .sofaEnabled = If(draft.SofaEnabled, 1UI, 0UI), .reserved = New UInteger(2) {},
                .yawDegrees = draft.Yaw, .pitchDegrees = draft.Pitch, .rollDegrees = draft.Roll, .reservedRotation = 0UI, .sofaPath = 路径数组(draft.SofaPath)}
            Dim rc = FFF3FP_SetMonitorAcousticsConfig(player, c)
            If rc <> 0 Then
                message = $"声学配置被拒绝（{rc}）；旧配置保留。"
                Return False
            End If
            receipt = id
            message = $"声学请求 #{id} 已排队；准备完成与 SOFA 实际启用分别回读。"
            Return True
        Catch ex As Exception When TypeOf ex Is ArgumentException OrElse TypeOf ex Is InvalidDataException OrElse TypeOf ex Is OverflowException
            message = ex.Message
            Return False
        End Try
    End Function

    Friend Function 应用命令(player As IntPtr, generation As UInteger, action As UInteger, value As UInteger, ByRef receipt As UInteger, ByRef message As String) As Boolean
        Dim s As New 声航设备快照
        If Not 读取处理快照(player, s) OrElse s.generation <> generation OrElse s.channels = 0UI OrElse s.enabled = 0UI Then
            message = "没有已启用的当前端点处理配置。"
            Return False
        End If
        If s.preparingRequest <> 0UI Then
            message = "新配置仍在准备，请等待回执。"
            Return False
        End If
        Try
            Dim id = 下个请求(处理请求, s.requestId)
            Dim c As New 声航设备命令 With {.size = 24UI, .version = 1UI, .generation = generation, .requestId = id, .action = action, .value = value}
            Dim rc = FFF3FP_ApplyMonitorProcessingCommand(player, c)
            If rc <> 0 Then
                message = $"处理命令被拒绝（{rc}），请重新读取当前状态。" & If(action = 2UI OrElse action = 3UI, " 同段匹配要求先关闭播放器动态响度归一化。", "")
                Return False
            End If
            receipt = id
            message = $"命令 #{id} 已排队；等待处理帧回执。"
            Return True
        Catch ex As OverflowException
            message = ex.Message
            Return False
        End Try
    End Function

    Private Function 下个请求(ByRef counter As UInteger, observed As UInteger) As UInteger
        counter = Math.Max(counter, observed)
        If counter = UInteger.MaxValue Then Throw New OverflowException("请求号已用尽，请重建播放会话。")
        counter += 1UI
        Return counter
    End Function

    Friend Function 单位矩阵() As Single()
        Dim m(575) As Single
        For i = 0 To 23
            m(i * 24 + i) = 1.0F
        Next
        Return m
    End Function

    Friend Function 读取文本(data As Byte()) As String
        If data Is Nothing Then Return ""
        Dim length = Array.IndexOf(data, CByte(0))
        If length < 0 Then length = data.Length
        Return System.Text.Encoding.UTF8.GetString(data, 0, length)
    End Function

    Friend Function 读取文本(data As UShort()) As String
        If data Is Nothing Then Return ""
        Dim length = Array.IndexOf(data, CUShort(0))
        If length < 0 Then length = data.Length
        Dim chars(length - 1) As Char
        For i = 0 To length - 1
            chars(i) = ChrW(CInt(data(i)))
        Next
        Return New String(chars)
    End Function

    Private Function 路径数组(path As String) As UShort()
        Dim data(1023) As UShort
        For i = 0 To path.Length - 1
            data(i) = CUShort(AscW(path(i)) And &HFFFF)
        Next
        Return data
    End Function

    Private Function 原生分支(b As 声航设备分支) As 声航设备原生分支
        Return New 声航设备原生分支 With {.matrixEnabled = If(b.MatrixEnabled, 1UI, 0UI), .layoutConfirmed = If(b.LayoutConfirmed, 1UI, 0UI),
            .smallMask = b.SmallMask, .subwooferMask = b.SubwooferMask, .lfeInputMask = b.LfeInputMask, .subwooferMuteMask = b.SubwooferMuteMask,
            .firEnabled = If(b.FirEnabled, 1UI, 0UI), .firDelayFrames = b.FirDelayFrames, .crossoverHz = b.CrossoverHz,
            .redirectedGainDb = b.RedirectedGainDb, .lfeGainDb = b.LfeGainDb, .polarityMask = b.PolarityMask,
            .matrix = CType(b.Matrix.Clone(), Single()), .trimDb = CType(b.TrimDb.Clone(), Single()), .delayMs = CType(b.DelayMs.Clone(), Single()), .firPath = 路径数组(b.FirPath)}
    End Function

    Private Function 托管分支(b As 声航设备原生分支) As 声航设备分支
        Return New 声航设备分支 With {.MatrixEnabled = b.matrixEnabled <> 0UI, .LayoutConfirmed = b.layoutConfirmed <> 0UI,
            .SmallMask = b.smallMask, .SubwooferMask = b.subwooferMask, .LfeInputMask = b.lfeInputMask, .SubwooferMuteMask = b.subwooferMuteMask,
            .FirEnabled = b.firEnabled <> 0UI, .FirDelayFrames = b.firDelayFrames, .CrossoverHz = b.crossoverHz, .RedirectedGainDb = b.redirectedGainDb,
            .LfeGainDb = b.lfeGainDb, .PolarityMask = b.polarityMask, .Matrix = CType(b.matrix.Clone(), Single()),
            .TrimDb = CType(b.trimDb.Clone(), Single()), .DelayMs = CType(b.delayMs.Clone(), Single()), .FirPath = 读取文本(b.firPath)}
    End Function

    Private Sub 范围(value As Single, lo As Single, hi As Single, label As String)
        If Not Single.IsFinite(value) OrElse value < lo OrElse value > hi Then Throw New InvalidDataException($"{label} 必须为 {lo} 至 {hi} 的有限数值。")
    End Sub

    Private Sub 校验路径(path As String, enabled As Boolean, label As String)
        If path Is Nothing OrElse path.Length > 1023 OrElse path.IndexOf(ChrW(0)) >= 0 Then Throw New InvalidDataException($"{label} 路径过长或无效。")
        ' GetFullPath用于校验格式；拒绝网络和设备路径。资产由原生worker读取，UI不提前改变当前节点。
        If path.Length > 0 Then
            If Not Global.System.IO.Path.IsPathFullyQualified(path) OrElse path.StartsWith("\", StringComparison.Ordinal) OrElse path.StartsWith("/", StringComparison.Ordinal) Then Throw New InvalidDataException($"{label} 仅支持本地绝对路径。")
            Global.System.IO.Path.GetFullPath(path)
            For i = 0 To path.Length - 1
                Dim c = path(i)
                If Char.IsControl(c) OrElse "<>""|?*".Contains(c) OrElse (c = ":"c AndAlso i <> 1) Then Throw New InvalidDataException($"{label} 路径含无效字符。")
                If Char.IsHighSurrogate(c) AndAlso (i + 1 >= path.Length OrElse Not Char.IsLowSurrogate(path(i + 1))) Then Throw New InvalidDataException($"{label} 路径含无效 UTF-16。")
                If Char.IsLowSurrogate(c) AndAlso (i = 0 OrElse Not Char.IsHighSurrogate(path(i - 1))) Then Throw New InvalidDataException($"{label} 路径含无效 UTF-16。")
            Next
        ElseIf enabled Then
            Throw New InvalidDataException($"请先选择{label}文件。")
        End If
    End Sub

    Friend Sub 校验处理(draft As 声航处理草稿, channels As UInteger, mask As UInteger)
        If draft Is Nothing OrElse draft.Branches Is Nothing OrElse draft.Branches.Length <> 2 OrElse channels = 0UI OrElse channels > 24UI Then Throw New InvalidDataException("设备配置或端点声道数无效。")
        范围(draft.FadeMs, 0, 100, "切换淡化 ms")
        范围(draft.MinimumMatchMs, 0, 60000, "最短匹配 ms")
        范围(draft.HeadroomDb, 0, 24, "峰值余量 dB")
        Dim active = (1UI << CInt(channels)) - 1UI
        For Each b In draft.Branches
            If b Is Nothing OrElse b.Matrix Is Nothing OrElse b.Matrix.Length <> 576 OrElse b.TrimDb Is Nothing OrElse b.TrimDb.Length <> 24 OrElse b.DelayMs Is Nothing OrElse b.DelayMs.Length <> 24 Then Throw New InvalidDataException("分支必须包含 24×24 矩阵及 24 路 trim/delay。")
            If ((b.SmallMask Or b.SubwooferMask Or b.LfeInputMask Or b.SubwooferMuteMask Or b.PolarityMask) And Not active) <> 0UI Then Throw New InvalidDataException("声道掩码超出当前 PCM 槽位。")
            If (b.SmallMask And b.SubwooferMask) <> 0UI OrElse (b.SubwooferMuteMask And Not b.SubwooferMask) <> 0UI Then Throw New InvalidDataException("小箱与低音炮不能重叠；静音低音炮必须已经安装。")
            If b.SmallMask <> 0UI AndAlso (Not b.LayoutConfirmed OrElse b.SubwooferMask = 0UI OrElse mask = 0UI) Then Throw New InvalidDataException("启用小箱分频前，须确认当前物理映射、真实 channel mask 和已安装低音炮。")
            范围(b.CrossoverHz, 20, 300, "分频 Hz")
            范围(b.RedirectedGainDb, -60, 12, "重定向低频 dB")
            范围(b.LfeGainDb, -60, 12, "原始 LFE dB")
            If Not b.FirEnabled AndAlso b.FirDelayFrames <> 0UI Then Throw New InvalidDataException("关闭 FIR 时，声明延迟必须为零。")
            校验路径(b.FirPath, b.FirEnabled, "校正 FIR WAV")
            For row = 0 To 23
                Dim sum As Double = 0
                For col = 0 To 23
                    Dim value = b.Matrix(row * 24 + col)
                    范围(value, -4, 4, "矩阵系数")
                    sum += Math.Abs(CDbl(value))
                Next
                If sum > 8 Then Throw New InvalidDataException("矩阵单行绝对系数和不得超过 8。")
                范围(b.TrimDb(row), -60, 12, "物理 trim dB")
                范围(b.DelayMs(row), 0, 500, "物理相对延迟 ms")
            Next
        Next
    End Sub

    Friend Sub 校验声学(draft As 声航声学草稿)
        If draft Is Nothing Then Throw New InvalidDataException("声学配置不能为空。")
        范围(draft.Yaw, -180, 180, "Yaw")
        范围(draft.Pitch, -180, 180, "Pitch")
        范围(draft.Roll, -180, 180, "Roll")
        校验路径(draft.SofaPath, draft.SofaEnabled, "SOFA")
    End Sub

    Friend Function 摘要(s As 声航设备快照) As String
        Dim branch = If(s.targetBranch = 0UI, "A", "B")
        Dim state = If(s.enabled = 0UI, "设备处理关闭", $"设备处理已启用 · 监听 {branch}{If(s.transitioning <> 0UI, "（淡化中）", "")}")
        Return state & $" · 准备 #{s.preparingRequest} / 失败 #{s.failedRequest}"
    End Function

    Friend Function 分支读数(s As 声航设备快照) As String
        Const 无读数 As String = "A/B 分支测点：—（尚无有效处理数据）"
        If s.size <> 192UI OrElse s.version <> 1UI OrElse s.enabled = 0UI OrElse s.processedFrames = 0UL OrElse
           s.channels = 0UI OrElse s.channels > 24UI OrElse s.sampleRate = 0UI OrElse
           s.rmsDb Is Nothing OrElse s.rmsDb.Length < 2 OrElse s.peakDb Is Nothing OrElse s.peakDb.Length < 2 OrElse
           s.headroomDb Is Nothing OrElse s.headroomDb.Length < 2 OrElse s.firTaps Is Nothing OrElse s.firTaps.Length < 2 Then Return 无读数
        Dim rows As New List(Of String)()
        For i = 0 To 1
            If Not Single.IsFinite(s.rmsDb(i)) OrElse Not Single.IsFinite(s.peakDb(i)) OrElse Not Single.IsFinite(s.headroomDb(i)) Then Return 无读数
            rows.Add($"{If(i = 0, "A", "B")} · RMS {s.rmsDb(i):0.00} dBFS / 采样峰值 {s.peakDb(i):0.00} dBFS / 余量 {s.headroomDb(i):0.00} dB / FIR {s.firTaps(i)} taps")
        Next
        Dim labels = {"A 分支削波", "B 分支削波", "输入削波", "非有限样本", "整数输出限幅"}
        Dim reasons As New List(Of String)()
        For i = 0 To labels.Length - 1
            If (s.overloadMask And (1UI << i)) <> 0UI Then reasons.Add(labels(i))
        Next
        rows.Add($"{If(s.measuredFrames > 0UL, "同段累计 RMS / 峰值", "最近 PCM 块 RMS / 峰值")} · 累计异常 0x{s.overloadMask:X} · {If(reasons.Count = 0, "无已记录异常", String.Join(" / ", reasons))}")
        Return String.Join("<br>", rows)
    End Function

    Friend Function 匹配原因(mask As UInteger) As String
        Dim labels = {"滤镜尚未预热", "同段样本不足", "静音或能量不足", "输入削波", "分支削波", "限幅介入", "时间轴分段", "处理未启用", "非有限样本", "峰值余量不足", "外部增益或动态归一化影响"}
        Dim result As New List(Of String)()
        For i = 0 To labels.Length - 1
            If (mask And (1UI << i)) <> 0UI Then result.Add(labels(i))
        Next
        Return If(result.Count > 0, String.Join(" / ", result), "无失效原因")
    End Function

    Friend Function 档案(draft As 声航处理草稿, acoustic As 声航声学草稿, monitor As 声航监听快照) As 声航设备档案
        校验处理(draft, monitor.channels, monitor.channelMask)
        校验声学(acoustic)
        If monitor.设备键 = "" Then Throw New InvalidDataException("端点没有稳定设备标识，不能保存绑定 Profile。")
        Dim p As New 声航设备档案 With {.EndpointKey = monitor.设备键, .SampleRate = monitor.sampleRate, .Channels = monitor.channels,
            .ChannelMask = monitor.channelMask, .Branches = draft.Branches, .FadeMs = draft.FadeMs, .MinimumMatchMs = draft.MinimumMatchMs,
            .HeadroomDb = draft.HeadroomDb, .Acoustics = acoustic}
        ' 深拷贝，存盘前的草稿不再引用后续UI编辑。
        Return JsonSerializer.Deserialize(Of 声航设备档案)(JsonSerializer.Serialize(p))
    End Function

    Friend Sub 保存档案(path As String, profile As 声航设备档案)
        Dim target = Global.System.IO.Path.GetFullPath(path)
        Dim temporary = target & "." & Guid.NewGuid().ToString("N") & ".tmp"
        Try
            File.WriteAllText(temporary, JsonSerializer.Serialize(profile, JSON选项), New Text.UTF8Encoding(False))
            If File.Exists(target) Then
                File.Replace(temporary, target, Nothing)
            Else
                File.Move(temporary, target)
            End If
        Finally
            ' temporary直接由已解析target加随机后缀产生，只删除本次写入的文件。
            If File.Exists(temporary) Then File.Delete(temporary)
        End Try
    End Sub

    Friend Function 读取档案(path As String, monitor As 声航监听快照, ByRef mismatch As Boolean) As 声航设备档案
        If New FileInfo(path).Length > 2 * 1024 * 1024 Then Throw New InvalidDataException("Profile 超过 2 MiB 上限。")
        Dim p = JsonSerializer.Deserialize(Of 声航设备档案)(File.ReadAllText(path))
        If p Is Nothing OrElse p.Schema <> 1 OrElse String.IsNullOrWhiteSpace(p.EndpointKey) OrElse p.SampleRate < 8000UI OrElse p.SampleRate > 192000UI OrElse p.Channels = 0UI OrElse p.Channels > 24UI Then Throw New InvalidDataException("Profile 版本或设备标识/格式无效。")
        Dim draft As New 声航处理草稿 With {.Branches = p.Branches, .FadeMs = p.FadeMs, .MinimumMatchMs = p.MinimumMatchMs, .HeadroomDb = p.HeadroomDb}
        校验处理(draft, p.Channels, p.ChannelMask)
        校验声学(p.Acoustics)
        mismatch = monitor.设备键 = "" OrElse Not String.Equals(p.EndpointKey, monitor.设备键, StringComparison.Ordinal) OrElse p.SampleRate <> monitor.sampleRate OrElse p.Channels <> monitor.channels OrElse p.ChannelMask <> monitor.channelMask
        If mismatch Then
            ' 仅导入可审查草稿；禁止把旧物理校准/矩阵悄悄落到新槽位。
            For Each b In p.Branches
                b.LayoutConfirmed = False
                b.SmallMask = 0UI : b.SubwooferMask = 0UI : b.SubwooferMuteMask = 0UI : b.LfeInputMask = 0UI
                b.PolarityMask = 0UI : b.MatrixEnabled = False : b.FirEnabled = False : b.FirDelayFrames = 0UI
                b.TrimDb = New Single(23) {} : b.DelayMs = New Single(23) {}
            Next
        End If
        Return p
    End Function

    Friend Function 导入矩阵(path As String) As Single()
        If New FileInfo(path).Length > 65536 Then Throw New InvalidDataException("矩阵 JSON 超过 64 KiB。")
        Dim m = JsonSerializer.Deserialize(Of Single())(File.ReadAllText(path))
        Dim draft As New 声航处理草稿()
        draft.Branches(0).Matrix = m
        校验处理(draft, 24UI, 0UI)
        Return m
    End Function

    Friend Sub 导出矩阵(path As String, matrix As Single())
        File.WriteAllText(path, JsonSerializer.Serialize(matrix, JSON选项), New Text.UTF8Encoding(False))
    End Sub
End Module
