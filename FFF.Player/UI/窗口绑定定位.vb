''' <summary>主窗体与设置、播放列表等附属窗口的绑定定位纯函数，便于独立回归测试。</summary>
Friend Module 窗口绑定定位
    ''' <summary>窗口中心点至少落在一个非空显示器工作区内，才视为位置仍可见、无需重排。</summary>
    Friend Function 中心点在工作区内(窗口边界 As Rectangle, 工作区列表 As IEnumerable(Of Rectangle)) As Boolean
        If 窗口边界.Width <= 0 OrElse 窗口边界.Height <= 0 OrElse 工作区列表 Is Nothing Then Return False
        Dim 中心 = New Point(窗口边界.Left + 窗口边界.Width \ 2, 窗口边界.Top + 窗口边界.Height \ 2)
        For Each 工作区 In 工作区列表
            If 工作区.Width > 0 AndAlso 工作区.Height > 0 AndAlso 工作区.Contains(中心) Then Return True
        Next
        Return False
    End Function

    ''' <summary>判断当前位置是否仍处于贴靠目标附近（容差内视为贴靠，否则视为用户手动摆位）。</summary>
    Friend Function 处于贴靠容差内(当前位置 As Point, 目标贴靠位置 As Point, 容差像素 As Integer) As Boolean
        If 容差像素 < 0 Then Throw New ArgumentOutOfRangeException(NameOf(容差像素))
        Return Math.Abs(当前位置.X - 目标贴靠位置.X) <= 容差像素 AndAlso
               Math.Abs(当前位置.Y - 目标贴靠位置.Y) <= 容差像素
    End Function
End Module
