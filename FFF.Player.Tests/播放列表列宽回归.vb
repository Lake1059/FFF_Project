Imports FFF.Player

''' <summary>播放列表列宽按 LakeUI 设备像素与竖向滚动条占位口径回归。</summary>
Friend Module 播放列表列宽回归
    Friend Function 运行() As Integer
        Try
            测列表列宽度()
            Console.WriteLine("播放列表列宽回归通过。")
            Return 0
        Catch ex As Exception
            Console.Error.WriteLine(ex)
            Return 1
        End Try
    End Function

    Private Sub 测列表列宽度()
        ' 96 DPI、设计器默认 BorderSize=0/BorderRadius=10/Padding=10/ScrollBarWidth=10：
        ' content 464-10=454；竖向滚动条占位 10 + (10\2) + 2 - 0 = 17。
        断言(Form播放列表.计算列表列宽(464, 10, 0, 10, 10, 1.0F) = 437,
            "96 DPI 扣除内容内边距与竖向滚动条实际占位")
        ' 144 DPI：边框 1->CInt(1.5)=2，圆角 10->CInt(15)\2=7，滚动条 10->CInt(15)=15；
        ' content 696-4-15=677；滚动条占位 15+7+2-2=22。
        断言(Form播放列表.计算列表列宽(696, 15, 1, 10, 10, 1.5F) = 655,
            "144 DPI 以设备像素宽度与边框/滚动条缩放计算")
        ' 系统 96 DPI + LakeUI UIScale 1.5 的设备像素布局与 144 DPI 同口径。
        Dim 合成缩放 = CSng(96) / 96.0F * 1.5F
        断言(Form播放列表.计算列表列宽(696, 15, 0, 10, 10, 合成缩放) = 657,
            "系统 DPI 与 UI 倍率组合后按实际比例校准")
        断言(Form播放列表.计算列表列宽(200, 10, 1, 10, 0, 1.0F) = 188,
            "无滚动条时不预扣滚动条占位")
        断言(Form播放列表.计算列表列宽(0, 0, 0, 0, 0, 1.0F) = 1,
            "极窄客户区列宽至少为 1")
        Try
            Form播放列表.计算列表列宽(100, 0, 0, 0, 0, 0.0F)
            断言(False, "有效缩放比例<=0 必须拒绝")
        Catch ex As ArgumentOutOfRangeException
        End Try
        Try
            Form播放列表.计算列表列宽(100, -1, 0, 0, 0, 1.0F)
            断言(False, "负内边距必须拒绝")
        Catch ex As ArgumentOutOfRangeException
        End Try
    End Sub

    Private Sub 断言(条件 As Boolean, 说明 As String)
        If Not 条件 Then Throw New InvalidOperationException(说明)
    End Sub
End Module
