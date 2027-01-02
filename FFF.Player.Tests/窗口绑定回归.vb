Imports System
Imports System.Drawing
Imports FFF.Player

''' <summary>设置与播放列表窗口绑定、贴靠跟随和出屏校正的纯逻辑回归。</summary>
Friend Module 窗口绑定回归
    Friend Function 运行() As Integer
        Try
            测中心点工作区可见性()
            测贴靠容差判定()
            测贴靠目标边界()
            Console.WriteLine("窗口绑定回归通过。")
            Return 0
        Catch ex As Exception
            Console.Error.WriteLine(ex)
            Return 1
        End Try
    End Function

    Private Sub 测中心点工作区可见性()
        Dim 工作区 = New Rectangle() {New Rectangle(0, 0, 1920, 1040), New Rectangle(1920, 0, 2560, 1400)}
        断言(窗口绑定定位.中心点在工作区内(New Rectangle(100, 100, 600, 500), 工作区), "主屏内窗口位置可见")
        断言(窗口绑定定位.中心点在工作区内(New Rectangle(2500, 300, 600, 500), 工作区), "副屏内窗口位置可见")
        断言(Not 窗口绑定定位.中心点在工作区内(New Rectangle(5000, 100, 600, 500), 工作区), "全部移出屏幕的窗口判为出屏")
        断言(Not 窗口绑定定位.中心点在工作区内(New Rectangle(-2500, 100, 600, 500), 工作区), "左侧负坐标屏外窗口判为出屏")
        断言(Not 窗口绑定定位.中心点在工作区内(New Rectangle(0, 0, 0, 500), 工作区), "零宽窗口判为不可见")
        断言(Not 窗口绑定定位.中心点在工作区内(New Rectangle(10, 10, 400, 300), Array.Empty(Of Rectangle)()), "无工作区列表判为不可见")
        断言(Not 窗口绑定定位.中心点在工作区内(New Rectangle(10, 10, 400, 300), Nothing), "Nothing 工作区列表判为不可见")
    End Sub

    Private Sub 测贴靠容差判定()
        Dim 目标 = New Point(1280, 100)
        断言(窗口绑定定位.处于贴靠容差内(New Point(1280, 100), 目标, 8), "精确贴靠位置视为跟随")
        断言(窗口绑定定位.处于贴靠容差内(New Point(1287, 93), 目标, 8), "容差内偏移保持跟随")
        断言(Not 窗口绑定定位.处于贴靠容差内(New Point(1289, 100), 目标, 8), "超出 X 容差视为用户手动摆位")
        断言(Not 窗口绑定定位.处于贴靠容差内(New Point(1280, 91), 目标, 8), "超出 Y 容差视为用户手动摆位")
        Try
            窗口绑定定位.处于贴靠容差内(New Point(0, 0), 目标, -1)
            断言(False, "负容差必须抛出参数异常")
        Catch ex As ArgumentOutOfRangeException
        End Try
    End Sub

    Private Sub 测贴靠目标边界()
        Dim 工作区 = New Rectangle(0, 0, 1920, 1080)
        Dim 常规宿主 = New Rectangle(100, 80, 1000, 800)
        Dim 常规 = Form播放列表.计算贴靠目标边界(常规宿主, 360, 300, False, 工作区)
        断言(常规 = New Rectangle(1100, 80, 360, 800), "空间充足时贴靠主窗体右缘并与主窗体等高")

        Dim 靠边宿主 = New Rectangle(1500, 100, 1000, 800)
        Dim 居中回退 = Form播放列表.计算贴靠目标边界(靠边宿主, 360, 300, False, 工作区)
        断言(居中回退 = Form播放列表.计算居中显示边界(靠边宿主, 360, 300), "右侧贴靠超出工作区时回退为主窗体居中")

        Dim 最大化 = Form播放列表.计算贴靠目标边界(常规宿主, 360, 300, True, 工作区)
        断言(最大化 = Form播放列表.计算居中显示边界(常规宿主, 360, 300), "主窗体最大化时按居中显示边界计算")
    End Sub

    Private Sub 断言(条件 As Boolean, 说明 As String)
        If Not 条件 Then Throw New InvalidOperationException(说明)
    End Sub
End Module
