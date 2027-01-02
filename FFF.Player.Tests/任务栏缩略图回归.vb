Imports System
Imports System.Collections
Imports System.Drawing
Imports System.Reflection
Imports System.Windows.Forms
Imports FFF.Player

''' <summary>任务栏缩略图底部按钮回归：现有图标转换、按钮顺序、状态切换与点击转交。</summary>
Friend Module 任务栏缩略图回归

    Private 失败数 As Integer
    Private 用例数 As Integer

    Friend Function 运行() As Integer
        失败数 = 0
        用例数 = 0
        Try
            测图标转换()
            测按钮与状态切换()
            测点击转交()
        Catch ex As Exception
            失败数 += 1
            Console.WriteLine($"FAIL  未预期异常：{ex}")
        End Try
        Console.WriteLine()
        Console.WriteLine($"任务栏缩略图回归：{用例数} 条，失败 {失败数} 条")
        Return If(失败数 = 0, 0, 1)
    End Function

    Private Sub 检查(名称 As String, 实际 As Boolean, 期望 As Boolean)
        用例数 += 1
        If 实际 = 期望 Then
            Console.WriteLine($"ok    {名称}")
        Else
            失败数 += 1
            Console.WriteLine($"FAIL  {名称}    期望={期望}  实际={实际}")
        End If
    End Sub

    Private Sub 检查(名称 As String, 实际 As String, 期望 As String)
        用例数 += 1
        If String.Equals(实际, 期望, StringComparison.Ordinal) Then
            Console.WriteLine($"ok    {名称}")
        Else
            失败数 += 1
            Console.WriteLine($"FAIL  {名称}    期望=""{期望}""  实际=""{实际}""")
        End If
    End Sub

    Private Sub 检查(名称 As String, 实际 As Integer, 期望 As Integer)
        用例数 += 1
        If 实际 = 期望 Then
            Console.WriteLine($"ok    {名称}")
        Else
            失败数 += 1
            Console.WriteLine($"FAIL  {名称}    期望={期望}  实际={实际}")
        End If
    End Sub

    Private Function 取字段(对象 As Object, 名称 As String) As Object
        Return 对象.GetType().GetField(名称, BindingFlags.Instance Or BindingFlags.NonPublic).GetValue(对象)
    End Function

    Private Sub 测图标转换()
        Using 资源 = 播放器按钮图标资源.加载()
            For Each 图标类型 In {播放器按钮图标.播放, 播放器按钮图标.暂停,
                                  播放器按钮图标.倒退或上一个, 播放器按钮图标.前进或下一个}
                Using 图标 = 播放器任务栏缩略图.创建任务栏图标(资源.取得(图标类型))
                    检查($"{图标类型}:尺寸 16×16", 图标.Width = 16 AndAlso 图标.Height = 16, True)
                    Using 位图 = 图标.ToBitmap()
                        Dim 可见像素 As Integer = 0
                        For y = 0 To 位图.Height - 1
                            For x = 0 To 位图.Width - 1
                                If 位图.GetPixel(x, y).A > 0 Then 可见像素 += 1
                            Next
                        Next
                        检查($"{图标类型}:保留可见笔画", 可见像素 > 0, True)
                    End Using
                End Using
            Next
        End Using
    End Sub

    Private Sub 测按钮与状态切换()
        Dim 空操作 As Action = Sub()
                             End Sub
        Using 资源 = 播放器按钮图标资源.加载(),
              容器 As New Form With {.ShowInTaskbar = False},
              工具 As New 播放器任务栏缩略图(容器, 资源, 空操作, 空操作, 空操作)
            Dim 栏 = 取字段(工具, "工具栏")
            Dim 按钮 = CType(栏.GetType().GetProperty("Buttons").GetValue(栏), IList)
            检查("按钮数量", 按钮.Count, 3)
            检查("按钮顺序:上一个", CType(按钮(0).GetType().GetProperty("Tooltip").GetValue(按钮(0)), String), "上一个")
            检查("按钮顺序:播放", CType(按钮(1).GetType().GetProperty("Tooltip").GetValue(按钮(1)), String), "播放")
            检查("按钮顺序:下一个", CType(按钮(2).GetType().GetProperty("Tooltip").GetValue(按钮(2)), String), "下一个")
            Dim 初始图标 = 按钮(1).GetType().GetProperty("ButtonIcon").GetValue(按钮(1))
            检查("初始有播放图标", 初始图标 IsNot Nothing, True)

            工具.更新播放状态(播放状态.正在播放)
            检查("播放中:提示变为暂停", CType(按钮(1).GetType().GetProperty("Tooltip").GetValue(按钮(1)), String), "暂停")
            检查("播放中:切换为暂停图标", ReferenceEquals(按钮(1).GetType().GetProperty("ButtonIcon").GetValue(按钮(1)), 初始图标), False)

            工具.更新播放状态(播放状态.已暂停)
            检查("暂停后:提示恢复播放", CType(按钮(1).GetType().GetProperty("Tooltip").GetValue(按钮(1)), String), "播放")
            检查("暂停后:恢复播放图标", ReferenceEquals(按钮(1).GetType().GetProperty("ButtonIcon").GetValue(按钮(1)), 初始图标), True)
        End Using
    End Sub

    Private Sub 测点击转交()
        Dim 暂停次数 As Integer = 0, 上一个次数 As Integer = 0, 下一个次数 As Integer = 0
        Using 资源 = 播放器按钮图标资源.加载(),
              容器 As New Form With {.ShowInTaskbar = False},
              工具 As New 播放器任务栏缩略图(容器, 资源,
                Sub() 暂停次数 += 1, Sub() 上一个次数 += 1, Sub() 下一个次数 += 1)
            Dim 栏 = 取字段(工具, "工具栏")
            Dim 处理 = 栏.GetType().GetMethod("处理按钮点击", BindingFlags.Instance Or BindingFlags.NonPublic)
            For Each 序号 In {0, 1, 2}
                处理.Invoke(栏, New Object() {序号})
            Next
            检查("点击上一个转交", 上一个次数, 1)
            检查("点击播放暂停转交", 暂停次数, 1)
            检查("点击下一个转交", 下一个次数, 1)
        End Using
    End Sub
End Module
