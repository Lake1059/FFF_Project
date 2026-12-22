Imports FFF.Player

''' <summary>媒体信息详情列的设备像素、DPI 和滚动条宽度口径回归。</summary>
Friend Module 媒体信息宽度回归
    Friend Function 运行() As Integer
        Try
            测详情列宽度()
            Console.WriteLine("媒体信息宽度回归通过。")
            Return 0
        Catch ex As Exception
            Console.Error.WriteLine(ex)
            Return 1
        End Try
    End Function

    Private Sub 测详情列宽度()
        ' 96 DPI: content width 413 - padding 10 - two radius insets 10
        ' - scrollbar 10 - both 2px TrackRect margins = 379.
        断言(Form媒体信息.计算媒体参数列宽(413, 10, 1, 10, 10, 1.0F) = 379,
            "96 DPI 按 LakeUI 圆角内缩和滚动条实际占位")
        ' At 144 DPI, Dpi() rounds scaled dimensions using VB CInt before the
        ' scrollbar renderer halves the scaled radius.
        断言(Form媒体信息.计算媒体参数列宽(619, 15, 1, 10, 10, 1.5F) = 571,
            "144 DPI 使用设备像素重新校准")
        ' LakeUI's global UI scale multiplies the monitor DPI scale. At 96 DPI
        ' and UIScale 1.5, scrollbar/border geometry must match the 1.5x case.
        Dim 合成缩放 = CSng(96) / 96.0F * 1.5F
        断言(Form媒体信息.计算媒体参数列宽(619, 15, 1, 10, 10, 合成缩放) = 571,
            "系统 DPI 与 LakeUI UI 倍率组合后按实际比例校准")
        断言(Form媒体信息.计算媒体参数列宽(0, 0, 0, 0, 0, 1.0F) = 1,
            "极窄客户区列宽至少为 1")
        Try
            Form媒体信息.计算媒体参数列宽(100, 0, 0, 0, 0, 0.0F)
            断言(False, "有效缩放比例<=0 必须拒绝")
        Catch ex As ArgumentOutOfRangeException
        End Try
        Try
            Form媒体信息.计算媒体参数列宽(100, -1, 0, 0, 0, 96)
            断言(False, "负内边距必须拒绝")
        Catch ex As ArgumentOutOfRangeException
        End Try
    End Sub

    Private Sub 断言(条件 As Boolean, 说明 As String)
        If Not 条件 Then Throw New InvalidOperationException(说明)
    End Sub
End Module
