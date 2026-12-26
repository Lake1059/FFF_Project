Option Strict On
Imports FFF.Player

''' <summary>
''' 声航静音/独听状态的纯托管回归：不接播放器，验证 Mute 优先、按住独听令牌
''' 不会在刷新或外来命令后把主动静音悄悄解除，并验证状态摘要不伪造读数。
''' </summary>
Friend Module 声航静音测试
    Friend Function 运行() As Integer
        Dim 失败 As Integer = 0
        失败 += 检查摘要()
        失败 += 检查按住独听令牌()
        失败 += 检查模式与区间()
        If 失败 = 0 Then Console.WriteLine("声航静音回归：PASS") Else Console.WriteLine($"声航静音回归：FAIL {失败}")
        Return If(失败 = 0, 0, 1)
    End Function

    Private Function 新快照() As 声航监听快照
        Return New 声航监听快照 With {
            .size = 408UI, .version = 1UI, .generation = 2UI, .requestId = 3UI,
            .route = 1UI, .channels = 2UI, .sampleRate = 48000UI,
            .peak = New Single(23) {}, .rms = New Single(23) {}, .hold = New Single(23) {}
        }
    End Function

    Private Function 检查摘要() As Integer
        Dim 失败 As Integer = 0
        Dim s = 新快照()
        s.cut = 1UI
        s.testing = 1UI
        s.dimDb = -20.0F
        s.mode = 6UI
        s.soloMask = 1UI
        s.muteMask = 3UI
        Dim 摘要 = s.摘要
        For Each 项 In {"CUT", "测试中", "DIM -20 dB", "单声道", "独听", "静音"}
            If Not 摘要.Contains(项) Then
                Console.WriteLine($"FAIL 摘要缺少 {项}：{摘要}")
                失败 += 1
            End If
        Next
        ' 编码直通没有 PCM，不能沿用上一段的表值或伪造监听状态。
        s.route = 2UI
        If Not s.摘要.Contains("编码直通") Then
            Console.WriteLine($"FAIL 直通摘要错误：{s.摘要}")
            失败 += 1
        End If
        s.route = 3UI
        If Not s.摘要.Contains("不支持的 PCM 格式") Then
            Console.WriteLine($"FAIL 不支持格式摘要错误：{s.摘要}")
            失败 += 1
        End If
        Return 失败
    End Function

    Private Function 检查按住独听令牌() As Integer
        Dim 失败 As Integer = 0
        Dim 令牌 As New 声航按住独听 With {
            .播放器 = New IntPtr(1), .代 = 2UI, .请求号 = 3UI,
            .原独听 = 4UI, .原静音 = 8UI, .按住掩码 = 1UI, .活动 = True
        }
        Dim s = 新快照()
        s.soloMask = 1UI
        s.muteMask = 8UI
        If Not 令牌.仍拥有(New IntPtr(1), s) Then
            Console.WriteLine("FAIL 按住独听应拥有匹配状态")
            失败 += 1
        End If
        ' 外来命令解除静音后，旧令牌不能再把 solo 或 mute 写回去。
        s.muteMask = 0UI
        If 令牌.仍拥有(New IntPtr(1), s) Then
            Console.WriteLine("FAIL 按住独听不应覆盖已变化的静音掩码")
            失败 += 1
        End If
        s.muteMask = 8UI
        s.requestId = 4UI
        If 令牌.仍拥有(New IntPtr(1), s) Then
            Console.WriteLine("FAIL 按住独听不应跨请求号继续拥有")
            失败 += 1
        End If
        s.requestId = 3UI
        s.generation = 3UI
        If 令牌.仍拥有(New IntPtr(1), s) Then
            Console.WriteLine("FAIL 按住独听不应跨会话代次继续拥有")
            失败 += 1
        End If
        s.generation = 2UI
        s.route = 2UI
        If 令牌.仍拥有(New IntPtr(1), s) Then
            Console.WriteLine("FAIL 直通时按住独听不应生效")
            失败 += 1
        End If
        s.route = 1UI
        令牌.活动 = False
        If 令牌.仍拥有(New IntPtr(1), s) Then
            Console.WriteLine("FAIL 已结束的按住独听仍被认作有效")
            失败 += 1
        End If
        Return 失败
    End Function

    Private Function 检查模式与区间() As Integer
        Dim 失败 As Integer = 0
        If 声航监听.模式名(6UI) <> "单声道" OrElse 声航监听.模式名(99UI) <> "未知模式" Then
            Console.WriteLine("FAIL 监听模式名映射错误")
            失败 += 1
        End If
        Dim s = 新快照()
        s.subscribed = 1UI
        s.peak(0) = 0.5F
        If Not 声航监听.有区间峰(s, 声航区间标志.基线) Then
            Console.WriteLine("FAIL 基线区间应识别到峰值")
            失败 += 1
        End If
        If 声航监听.有区间峰(s, 声航区间标志.无新增) Then
            Console.WriteLine("FAIL 无新增区间不应报告峰值")
            失败 += 1
        End If
        s.peak(0) = -1.0F
        s.peak(1) = -1.0F
        If 声航监听.有区间峰(s, 声航区间标志.基线) Then
            Console.WriteLine("FAIL 无效峰值不应报告有数据")
            失败 += 1
        End If
        Dim 说明 = 声航监听.区间说明(声航区间标志.基线 Or 声航区间标志.缺口)
        If Not 说明.Contains("基线") OrElse Not 说明.Contains("缺口") Then
            Console.WriteLine($"FAIL 区间说明缺少标记：{说明}")
            失败 += 1
        End If
        Return 失败
    End Function
End Module
