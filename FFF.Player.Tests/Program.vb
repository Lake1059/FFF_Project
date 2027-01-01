Friend Module Program
    <STAThread>
    Public Function Main(参数 As String()) As Integer
        For Each 项 In 参数
            If String.Equals(项, "--soundscape-preset-tests", StringComparison.OrdinalIgnoreCase) Then
                Return 声航用户预设测试.运行()
            End If
            If String.Equals(项, "--soundscape-ui-smoke-dx11", StringComparison.OrdinalIgnoreCase) Then
                Return If(设置LakeUI后端(LakeUI.RenderBackend.Direct3D11), 声航界面冒烟.运行(LakeUI.RenderBackend.Direct3D11), 1)
            End If
            If String.Equals(项, "--soundscape-ui-smoke-dx12", StringComparison.OrdinalIgnoreCase) Then
                Return If(设置LakeUI后端(LakeUI.RenderBackend.Direct3D12), 声航界面冒烟.运行(LakeUI.RenderBackend.Direct3D12), 1)
            End If
            If String.Equals(项, "--soundscape-mute-dx11", StringComparison.OrdinalIgnoreCase) Then
                Return If(设置LakeUI后端(LakeUI.RenderBackend.Direct3D11), 声航静音测试.运行(), 1)
            End If
            If String.Equals(项, "--soundscape-mute-dx12", StringComparison.OrdinalIgnoreCase) Then
                Return If(设置LakeUI后端(LakeUI.RenderBackend.Direct3D12), 声航静音测试.运行(), 1)
            End If
            If String.Equals(项, "--hrtf-dx11", StringComparison.OrdinalIgnoreCase) Then
                Return 运行Hrtf(LakeUI.RenderBackend.Direct3D11)
            End If
            If String.Equals(项, "--hrtf-dx12", StringComparison.OrdinalIgnoreCase) Then
                Return 运行Hrtf(LakeUI.RenderBackend.Direct3D12)
            End If
            If String.Equals(项, "--soundscape-suite-dx11", StringComparison.OrdinalIgnoreCase) Then
                Return 运行声航套件(LakeUI.RenderBackend.Direct3D11)
            End If
            If String.Equals(项, "--soundscape-suite-dx12", StringComparison.OrdinalIgnoreCase) Then
                Return 运行声航套件(LakeUI.RenderBackend.Direct3D12)
            End If
            If String.Equals(项, "--hrtf", StringComparison.OrdinalIgnoreCase) Then
                Return HrtfLibraryTests.运行() Or HrtfTrialsTests.Run() Or HrtfIntegrationTests.Run()
            End If
            If String.Equals(项, "--bluray-drop-regression", StringComparison.OrdinalIgnoreCase) Then
                Return 蓝光拖放回归.运行()
            End If
            If String.Equals(项, "--security-regression", StringComparison.OrdinalIgnoreCase) Then
                Return 安全修复回归.运行()
            End If
            If String.Equals(项, "--360-identification-regression", StringComparison.OrdinalIgnoreCase) Then
                Return 播放器360识别回归.运行()
            End If
            If String.Equals(项, "--pr57-fixes-regression", StringComparison.OrdinalIgnoreCase) Then
                Return PR57修复回归.运行()
            End If
            If String.Equals(项, "--settings-designer-regression", StringComparison.OrdinalIgnoreCase) Then
                Return 设置页回归.运行()
            End If
            If String.Equals(项, "--settings-page-smoke", StringComparison.OrdinalIgnoreCase) Then
                Return 高级页冒烟.运行()
            End If
            If String.Equals(项, "--content-size-regression", StringComparison.OrdinalIgnoreCase) Then
                Return 窗口内容尺寸回归.运行()
            End If
            If String.Equals(项, "--module-abi-regression", StringComparison.OrdinalIgnoreCase) OrElse
               String.Equals(项, "--external-module-abi-regression", StringComparison.OrdinalIgnoreCase) Then
                Return 外部模块ABI回归.运行()
            End If
            If String.Equals(项, "--raw-file-association-regression", StringComparison.OrdinalIgnoreCase) Then
                Return 文件关联回归.运行()
            End If
            If String.Equals(项, "--bluetooth-latency-regression", StringComparison.OrdinalIgnoreCase) Then
                Return 蓝牙延迟策略测试.运行()
            End If
            If String.Equals(项, "--ai-pack-lifecycle-regression", StringComparison.OrdinalIgnoreCase) Then
                Return 包生命周期回归.运行()
            End If
            If String.Equals(项, "--playback-progress-regression", StringComparison.OrdinalIgnoreCase) Then
                Return 播放进度回归.运行()
            End If
            If String.Equals(项, "--smtc-mapping-regression", StringComparison.OrdinalIgnoreCase) Then
                Return 系统媒体映射回归.运行()
            End If
            If String.Equals(项, "--smtc-runtime-smoke", StringComparison.OrdinalIgnoreCase) Then
                Return 系统媒体会话冒烟.运行()
            End If
            If String.Equals(项, "--ai-pack-resource-regression", StringComparison.OrdinalIgnoreCase) Then
                Return 内置资源回归.运行()
            End If
            If String.Equals(项, "--first-frame-event-regression", StringComparison.OrdinalIgnoreCase) Then
                Return 首帧事件解析回归.运行()
            End If
            If String.Equals(项, "--decode-adapter-readback-regression", StringComparison.OrdinalIgnoreCase) Then
                Return 解码适配器读取回归.运行()
            End If
            If String.Equals(项, "--decoder-fallback-toggle-regression", StringComparison.OrdinalIgnoreCase) Then
                Return 解码器回退切换回归.运行()
            End If
            If String.Equals(项, "--soundscape-mute-regression", StringComparison.OrdinalIgnoreCase) Then
                Return 声航静音测试.运行()
            End If
            If String.Equals(项, "--soundscape-ui-smoke", StringComparison.OrdinalIgnoreCase) Then
                Return 声航界面冒烟.运行()
            End If
        Next
        Console.WriteLine("可用套件：--soundscape-suite-dx11|dx12 (GUI smoke + mute + HRTF)；--soundscape-ui-smoke-dx11|dx12  --soundscape-mute-dx11|dx12  --hrtf-dx11|dx12；以及 --bluray-drop-regression --security-regression 等")
        Return 2
    End Function

    Private Function 设置LakeUI后端(后端 As LakeUI.RenderBackend) As Boolean
        Try
            Dim 结果 = LakeUI.GlobalOptions.SetRenderBackendAsync(后端).GetAwaiter().GetResult()
            Dim 可用 = 结果 = LakeUI.BackendSelectionResult.AlreadyActive OrElse
                结果 = LakeUI.BackendSelectionResult.Switched OrElse
                结果 = LakeUI.BackendSelectionResult.SelectedForStartup
            Console.WriteLine($"INFO LakeUI {后端} 请求结果={结果}")
            ' SelectedForStartup is a valid result before the first GPU-backed
            ' control forces device creation. The UI smoke performs the stronger
            ' post-window ActiveBackend assertion in the same test process.
            Return 可用
        Catch ex As Exception
            Console.WriteLine($"FAIL LakeUI {后端} 初始化失败：{ex.Message}")
            Return False
        End Try
    End Function

    Private Function 运行Hrtf(后端 As LakeUI.RenderBackend) As Integer
        If Not 设置LakeUI后端(后端) Then Return 1
        Return HrtfLibraryTests.运行() Or HrtfTrialsTests.Run() Or HrtfIntegrationTests.Run()
    End Function

    Private Function 运行声航套件(后端 As LakeUI.RenderBackend) As Integer
        If Not 设置LakeUI后端(后端) Then Return 1
        Dim 结果 = 声航界面冒烟.运行(后端)
        If 结果 <> 0 Then Return 结果
        结果 = 声航静音测试.运行()
        If 结果 <> 0 Then Return 结果
        Return HrtfLibraryTests.运行() Or HrtfTrialsTests.Run() Or HrtfIntegrationTests.Run()
    End Function
End Module
