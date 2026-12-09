Imports System
Imports System.Reflection
Imports System.Threading
Imports FFF.Player

''' <summary>解码器切换按钮的状态回归：目标必须从“实际解码器”翻，而不是从
''' “上次请求”翻。内核把 GPU 回退到 CPU 后，偏好仍可能是 GPU；旧逻辑第一次
''' 点击会再请求 CPU，界面看起来没反应。跑法：
''' FFF.Player.Tests.exe --decoder-fallback-toggle-regression</summary>
Friend Module 解码器回退切换回归

    Private 失败数 As Integer
    Private 用例数 As Integer

    Friend Function 运行() As Integer
        失败数 = 0
        用例数 = 0
        测回退后首次点击请求GPU()
        测正常GPU首次点击请求CPU()
        测VRR绑定降级不崩溃()

        Console.WriteLine()
        Console.WriteLine($"解码器回退切换回归：{用例数} 条，失败 {失败数} 条")
        Return If(失败数 = 0, 0, 1)
    End Function

    Private Sub 测回退后首次点击请求GPU()
        Using 控制器 As New 播放器控制器(Function() IntPtr.Zero, New SynchronizationContext(), 解码模式.CPU)
            ' 内核已经回退到 CPU，但用户上一次请求仍是 GPU，宿主会话配置也仍是 GPU。
            设字段(控制器, "当前解码器", 解码模式.CPU)
            设字段(控制器, "用户解码器偏好", 解码模式.GPU)
            设字段(控制器, "当前会话解码器配置", 解码模式.GPU)
            设字段(控制器, "当前文件路径", String.Empty)

            Dim 说明 = 控制器.切换解码器()

            检查("回退后首次点击回到 GPU", 控制器.解码器 = 解码模式.GPU)
            检查("回退后首次点击同步偏好", 控制器.解码器偏好 = 解码模式.GPU)
            检查("回退后首次点击返回 GPU 说明", String.Equals(说明, "GPU", StringComparison.Ordinal))
        End Using
    End Sub

    Private Sub 测正常GPU首次点击请求CPU()
        Using 控制器 As New 播放器控制器(Function() IntPtr.Zero, New SynchronizationContext(), 解码模式.GPU)
            设字段(控制器, "当前解码器", 解码模式.GPU)
            设字段(控制器, "用户解码器偏好", 解码模式.CPU)
            设字段(控制器, "当前会话解码器配置", 解码模式.GPU)
            设字段(控制器, "当前文件路径", String.Empty)

            Dim 说明 = 控制器.切换解码器()

            检查("正常 GPU 首次点击切到 CPU", 控制器.解码器 = 解码模式.CPU)
            检查("正常 GPU 首次点击同步偏好", 控制器.解码器偏好 = 解码模式.CPU)
            检查("正常 GPU 首次点击返回 CPU 说明", String.Equals(说明, "CPU", StringComparison.Ordinal))
        End Using
    End Sub

    Private Sub 测VRR绑定降级不崩溃()
        ' 绑定缺失/解析失败路径：旧 DLL 没有 FFF3FP_SetVrrConfig 导出时，能力属性必须答
        ' False、封装必须返回 False，而不是抛 EntryPointNotFoundException；控制器在无
        ' 会话时调用同样静默返回。本用例不打开媒体、不依赖 GPU/窗口。
        Dim 能力可查询 = True
        Dim 封装降级 = True
        Try
            Dim 能力 = 播放器原生接口.支持VRR配置
            Console.WriteLine($"      当前内核 VRR 入口可用 = {能力}")
            封装降级 = 播放器原生接口.设置VRR配置(Nothing, True) AndAlso
                       播放器原生接口.设置VRR配置(Nothing, False)
        Catch ex As Exception
            能力可查询 = False
            Console.WriteLine("      异常：" & ex.GetType().Name & " - " & ex.Message)
        End Try
        检查("VRR 能力属性与封装不抛异常", 能力可查询)
        检查("VRR 无导出/无效句柄时返回不支持(False)", 封装降级 = False)

        Using 控制器 As New 播放器控制器(Function() IntPtr.Zero, New SynchronizationContext(), 解码模式.CPU)
            Dim 控制器静默 = True
            Try
                控制器.设置VRR(True)
                控制器.设置VRR(False)
            Catch ex As Exception
                控制器静默 = False
                Console.WriteLine("      异常：" & ex.GetType().Name & " - " & ex.Message)
            End Try
            检查("无会话时控制器 VRR 开关静默返回", 控制器静默)
        End Using
    End Sub

    Private Sub 设字段(目标 As Object, 名称 As String, 值 As Object)
        Dim 字段 = 目标.GetType().GetField(名称, BindingFlags.Instance Or BindingFlags.NonPublic)
        If 字段 Is Nothing Then Throw New InvalidOperationException($"找不到字段：{名称}")
        字段.SetValue(目标, 值)
    End Sub

    Private Sub 检查(名称 As String, 条件 As Boolean)
        用例数 += 1
        If Not 条件 Then
            失败数 += 1
            Console.WriteLine($"  [失败] {名称}")
        End If
    End Sub
End Module
