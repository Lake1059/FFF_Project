Imports FFF.Player

''' <summary>截图文件格式应由当前实际输出模式决定。</summary>
Friend Module 截图导出回归
    Friend Function 运行() As Integer
        Try
            断言(Not 播放器画面菜单控制器.应输出Jxl(色彩输出模式.映射到SDR),
                "SDR 输出只保存 PNG")
            断言(Not 播放器画面菜单控制器.应输出Jxl(色彩输出模式.原始HDR按SDR呈现),
                "HDR 源按 SDR 输出时只保存 PNG")
            断言(播放器画面菜单控制器.应输出Jxl(色彩输出模式.峰值映射HDR),
                "实际 HDR 输出同时保存 PNG 与 JXL")
            断言(Not 播放器画面菜单控制器.应输出Jxl(Nothing),
                "没有快照时安全地只保存 PNG")
            If IO.File.Exists(IO.Path.Combine(AppContext.BaseDirectory, "FFF.Native.dll")) AndAlso
               播放器原生接口.支持截图Jxl Then
                断言(播放器原生接口.支持截图Jxl与Png,
                    "提供 JXL 导出的内核也应解析同帧成对导出 ABI")
            End If
            测同帧截图缓冲区容量()
            Console.WriteLine("截图导出回归通过。")
            Return 0
        Catch ex As Exception
            Console.Error.WriteLine(ex)
            Return 1
        End Try
    End Function

    Private Sub 测同帧截图缓冲区容量()
        Dim 字节数 As UInteger
        断言(播放器会话.尝试计算同帧截图缓冲区大小(160UI, 90UI, 字节数) AndAlso
             字节数 = 57600UI, "同帧截图按 BGRA8 字节数计算")
        断言(Not 播放器会话.尝试计算同帧截图缓冲区大小(0UI, 90UI, 字节数) AndAlso
             字节数 = 0UI, "零宽度不分配缓冲区")
        断言(Not 播放器会话.尝试计算同帧截图缓冲区大小(8193UI, 8192UI, 字节数) AndAlso
             字节数 = 0UI, "超过 256 MiB 的截图拒绝分配")
        断言(Not 播放器会话.尝试计算同帧截图缓冲区大小(UInteger.MaxValue, 1UI, 字节数) AndAlso
             字节数 = 0UI, "超过托管位图尺寸范围的宽度拒绝分配")
    End Sub

    Private Sub 断言(条件 As Boolean, 说明 As String)
        If Not 条件 Then Throw New InvalidOperationException(说明)
    End Sub
End Module
