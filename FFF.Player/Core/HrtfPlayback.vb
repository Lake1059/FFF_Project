Option Strict On
Imports System.Runtime.InteropServices
Imports System.Text
Imports System.Threading.Tasks

Friend NotInheritable Class HrtfPlayback
    Implements IDisposable

    <DllImport(播放器原生接口.动态库名称, CallingConvention:=CallingConvention.Cdecl, CharSet:=CharSet.Unicode, ExactSpelling:=True)>
    Private Shared Function FFF3FP_RenderHrtfPreview(path As String, rate As UInteger, <Out> samples As Single(), capacity As UInteger, reason As StringBuilder, chars As UInteger) As Integer
    End Function

    <DllImport(播放器原生接口.动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Private Shared Function FFF3FP_HrtfPreviewControl(player As IntPtr, generation As UInteger, rate As UInteger, samples As Single(), frames As UInteger, command As UInteger) As Integer
    End Function

    Private ReadOnly getPlayer As Func(Of IntPtr)
    Private ReadOnly clips As New Dictionary(Of String, Single())
    Private player As IntPtr
    Private endpoint As 声航监听快照
    Private closed, playing As Boolean

    Friend Sub New(getPlayer As Func(Of IntPtr))
        Me.getPlayer = getPlayer
    End Sub

    Friend Async Function PrepareAsync(models As HrtfModel()) As Task
        player = getPlayer.Invoke()
        If player = IntPtr.Zero OrElse Not 声航监听.读取(player, endpoint) OrElse Not endpoint.可监听 OrElse
            endpoint.channels <> 2UI OrElse endpoint.target <> 2UI Then
            Throw New InvalidOperationException("请播放有声节目，选择双声道 PCM 耳机监听。")
        End If
        Dim rate = endpoint.sampleRate
        If rate <> 44100UI AndAlso rate <> 48000UI AndAlso rate <> 96000UI Then Throw New InvalidOperationException("试听支持 44.1、48 或 96 kHz。")
        For Each model In models
            If closed Then Throw New OperationCanceledException()
            ' 渲染前逐模型核对：测试期间同路径文件被替换时，不能把新内容当成已勾选的刺激。
            If Not HrtfLibrary.VerifyContent(model) Then
                Throw New InvalidOperationException($"{model.Name} 的文件内容已改变，请重新导入后再试听。")
            End If
            Dim samples = Await Task.Run(Function() Render(model, rate))
            clips.Add(model.Id, samples)
        Next
    End Function

    Private Shared Function Render(model As HrtfModel, rate As UInteger) As Single()
        Dim data(CInt(rate) * 16 - 1) As Single
        Dim reason As New StringBuilder(512)
        If FFF3FP_RenderHrtfPreview(model.FilePath, rate, data, CUInt(data.Length), reason, 512UI) <> 0 Then
            Throw New InvalidOperationException($"{model.Name} 无法渲染。{reason}")
        End If
        Return data
    End Function

    Private Function Control(command As UInteger, Optional samples As Single() = Nothing) As Integer
        If closed OrElse player <> getPlayer.Invoke() Then Return -1
        Return FFF3FP_HrtfPreviewControl(player, endpoint.generation, endpoint.sampleRate, samples, If(samples Is Nothing, 0UI, endpoint.sampleRate), command)
    End Function

    Friend Async Function PlayAsync(id As String, direction As Integer) As Task
        Dim clip(CInt(endpoint.sampleRate) * 2 - 1) As Single
        Array.Copy(clips(id), direction * clip.Length, clip, 0, clip.Length)
        If playing OrElse Control(1UI, clip) <> 1 Then Throw New InvalidOperationException("请保持耳机播放并关闭静音、独听、旁路和设备处理。")
        playing = True
        Try
            For attempt = 1 To 80
                Await Task.Delay(30)
                Select Case Control(2UI)
                    Case 2
                        Return
                    Case 1
                        Continue For
                    Case Else
                        Throw New InvalidOperationException("试听中断，请检查播放状态和监听端点。")
                End Select
            Next
            Control(0UI)
            Throw New TimeoutException("试听超时，请重新播放。")
        Finally
            playing = False
        End Try
    End Function

    Public Sub Dispose() Implements IDisposable.Dispose
        If playing Then Control(0UI)
        closed = True
        clips.Clear()
    End Sub
End Class
