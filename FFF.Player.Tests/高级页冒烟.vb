Imports FFF.Player
Imports System.Collections.Generic
Imports System.Drawing
Imports System.Linq
Imports System.Reflection
Imports System.Text
Imports System.Windows.Forms

''' <summary>高级页冒烟：验证宿主外壳只在能力 7 可用时注册「特殊输出协议」页；
''' 可用时再验证模块注入的选择/开关/状态项能被渲染；选择显示器前开关必须禁用。
''' 期望标题从模块读取，不在宿主测试里写死模块文案。不显示窗口，不碰系统 HDR。</summary>
Friend Module 高级页冒烟
    Friend Function 运行() As Integer
        Dim 失败 As Integer = 0
        Try
            失败 += 运行布局回归()
            Using 设置页 As New Form设置()
                Dim 导航 = 取得导航控件(设置页)
                If 导航 Is Nothing Then
                    Console.WriteLine("高级页：找不到设置导航")
                    Return 1
                End If

                ' 行为断言：基础导航项（不含分隔符/描述项）数量 ≥ 4，证明导航真的建起来了，
                ' 而不是只断言"控件非空"。
                Dim 基础项数 = 导航.Items.Where(Function(项) Not 项.IsSeparator AndAlso Not 项.IsDescription).Count()
                If 基础项数 < 4 Then
                    Console.WriteLine($"高级页：基础导航项不足 4（实际 {基础项数}）")
                    失败 += 1
                End If

                Dim 能力可用 = 外部模块接口.扩展设置可用()
                Dim 有高级标签 = 导航.Items.Any(
                    Function(项) String.Equals(项.Text, "特殊输出协议", StringComparison.Ordinal))
                Dim 模块页面 = 取得高级页面(设置页)

                Console.WriteLine("高级页：能力7=" & 能力可用.ToString())
                Console.WriteLine("高级页标签：" & 有高级标签.ToString())

                If Not 能力可用 Then
                    ' 模块缺席/未解锁/未声明能力：高级页必须完全不存在，不显示宿主文案。
                    If 有高级标签 Then
                        Console.WriteLine("高级页：能力7不可用但存在高级标签")
                        失败 += 1
                    End If
                    If 模块页面 IsNot Nothing Then
                        Console.WriteLine("高级页：能力7不可用但创建了高级页")
                        失败 += 1
                    End If
                    ' 行为断言：能力位关闭时，导航里不得残留仍绑定模块页的高级项。
                    For Each 项 In 导航.Items
                        If String.Equals(项.Text, "特殊输出协议", StringComparison.Ordinal) AndAlso
                           项.BoundControl IsNot Nothing Then
                            Console.WriteLine("高级页：能力7关闭时残留项仍绑定模块页")
                            失败 += 1
                        End If
                    Next

                    ' 假模块分支 9 锁定；验证解锁成功后同一设置窗口能补出页面。
                    If String.Equals(Environment.GetEnvironmentVariable("FFF_TEST_MODULE_BRANCH"),
                                     "9", StringComparison.Ordinal) Then
                        Dim 详情 As String = Nothing
                        Dim 结果 = 外部模块接口.提交解锁码("good", 详情)
                        Console.WriteLine("高级页：锁定解锁结果=" & 结果.ToString())
                        If 结果 <> 外部模块接口.解锁结果.已接受 AndAlso
                           结果 <> 外部模块接口.解锁结果.已接受未落盘 Then
                            Console.WriteLine("高级页：假模块解锁未成功 " & If(详情, ""))
                            失败 += 1
                        Else
                            设置页.刷新扩展设置页(True)
                            Dim 解锁后标签 = 导航.Items.Any(
                                Function(项) String.Equals(项.Text, "特殊输出协议", StringComparison.Ordinal))
                            Dim 解锁后页面 = 取得高级页面(设置页)
                            Console.WriteLine("高级页：解锁后标签=" & 解锁后标签.ToString())
                            If Not 解锁后标签 Then
                                Console.WriteLine("高级页：解锁后缺少高级标签")
                                失败 += 1
                            End If
                            If 解锁后页面 Is Nothing Then
                                Console.WriteLine("高级页：解锁后未创建高级页")
                                失败 += 1
                            Else
                                失败 += 检查模块页面(解锁后页面)
                            End If
                        End If
                    End If
                Else
                    If Not 有高级标签 Then
                        Console.WriteLine("高级页：能力7可用但缺少高级标签")
                        失败 += 1
                    Else
                        Dim 高级索引 = 导航.Items.ToList().FindIndex(
                            Function(项) String.Equals(项.Text, "特殊输出协议", StringComparison.Ordinal))
                        If 高级索引 < 0 OrElse 高级索引 <> 导航.Items.Count - 1 Then
                            Console.WriteLine("高级页：特殊输出协议未在导航最末")
                            失败 += 1
                        End If
                        If 高级索引 >= 0 Then
                            Dim 高级项 = 导航.Items(高级索引)
                            ' 行为断言：高级导航项确实绑定到刚装载的模块页。
                            If 高级项.BoundControl IsNot 模块页面 Then
                                Console.WriteLine("高级页：高级导航项未绑定到模块页")
                                失败 += 1
                            End If
                            ' 行为断言：高级页存在且可被选中切到。
                            导航.SelectedIndex = 高级索引
                            If 导航.SelectedIndex <> 高级索引 Then
                                Console.WriteLine("高级页：无法切到高级导航页")
                                失败 += 1
                            End If
                        End If
                    End If
                    If 模块页面 Is Nothing Then
                        Console.WriteLine("高级页：能力7可用但未创建高级页")
                        失败 += 1
                    Else
                        失败 += 检查模块页面(模块页面)
                    End If
                End If
            End Using
        Catch ex As Exception
            Console.WriteLine("高级页冒烟异常：" & ex.ToString())
            Return 1
        End Try
        Console.WriteLine("高级页冒烟：" & If(失败 = 0, "通过", 失败.ToString() & " 项失败"))
        Return If(失败 = 0, 0, 1)
    End Function

    Private Function 取得导航控件(设置页 As Form设置) As LakeUI.ModernTabListControl
        Dim 类型 = GetType(Form设置)
        ' Friend WithEvents 控件编译后字段名带 _ 前缀（_ModernTabListControl1），
        ' 反射按设计器原名取不到，两个名字都尝试。
        For Each 候选名 In {"ModernTabListControl1", "_ModernTabListControl1"}
            Dim 字段 = 类型.GetField(
                候选名,
                BindingFlags.Instance Or BindingFlags.NonPublic Or BindingFlags.Public)
            If 字段 IsNot Nothing Then
                Dim 控件 = TryCast(字段.GetValue(设置页), LakeUI.ModernTabListControl)
                If 控件 IsNot Nothing Then Return 控件
            End If
        Next
        Return Nothing
    End Function

    Private Function 取得高级页面(设置页 As Form设置) As Form设置_高级
        Dim 字段 = GetType(Form设置).GetField(
            "高级页面",
            BindingFlags.Instance Or BindingFlags.NonPublic Or BindingFlags.Public)
        Return TryCast(字段?.GetValue(设置页), Form设置_高级)
    End Function

    Private Function 检查模块页面(页 As Form设置_高级) As Integer
        If String.Equals(Environment.GetEnvironmentVariable("FFF_TEST_SKIP_SETTINGS_ITEMS"),
                         "1", StringComparison.Ordinal) Then
            Return 0
        End If
        Dim 失败 As Integer = 0
        页.初始化页面()
        Dim 行列表 = 页.取行面板()
        If 行列表 Is Nothing Then
            Console.WriteLine("高级页：找不到内容行")
            Return 1
        End If
        Console.WriteLine("高级页控件数：" & 行列表.Count.ToString())

        ' 期望项从页面实际装载的模块实例读取，验证页面没有写死标题/说明。
        Dim 模块字段 = GetType(Form设置_高级).GetField(
            "模块实例", BindingFlags.Instance Or BindingFlags.NonPublic)
        Dim 页面模块 = TryCast(模块字段?.GetValue(页), 外部模块实例)
        Dim 期望项 As New List(Of 外部设置项)()
        Dim 模块原因 As String = Nothing
        If 页面模块 IsNot Nothing Then
            For Each 项 In 页面模块.读取扩展设置(模块原因)
                If 项.类型 = 0UI OrElse 项.类型 = 1UI OrElse 项.类型 = 2UI Then
                    期望项.Add(项)
                End If
            Next
        End If

        If 期望项.Count = 0 Then
            Console.WriteLine("高级页：模块没有提供可显示项 " & If(模块原因, ""))
            失败 += 1
        Else
            Console.WriteLine("高级页：模块项=" &
                              String.Join(",", 期望项.Select(Function(项) 项.标识)))
            If 行列表.Count <> 期望项.Count Then
                Console.WriteLine("高级页：期望 " & 期望项.Count.ToString() &
                                  " 行（模块注入项），实际 " &
                                  行列表.Count.ToString())
                失败 += 1
            End If
            Dim 全部文本 As String = 收集文本(页.内容根面板)
            For Each 项 In 期望项
                If Not 全部文本.Contains(项.标题) Then
                    Console.WriteLine("高级页：缺少模块标题 " & 项.标题)
                    失败 += 1
                End If
                If Not String.IsNullOrWhiteSpace(项.说明) AndAlso
                   Not 全部文本.Contains(项.说明) Then
                    Console.WriteLine("高级页：缺少模块说明 " & 项.标题)
                    失败 += 1
                End If
            Next

            Dim 未选显示器 = 期望项.Any(Function(项) 项.类型 = 1UI AndAlso 项.选择索引 < 0)
            If 未选显示器 Then
                Dim 开关 = 收集开关(页.内容根面板)
                Console.WriteLine("高级页：未选显示器时开关数=" & 开关.Count.ToString() &
                                  "，启用=" & String.Join(",",
                                     开关.Select(Function(项) 项.Enabled.ToString())))
                If 开关.Any(Function(项) 项.Enabled) Then
                    Console.WriteLine("高级页：未选显示器时开关仍可操作")
                    失败 += 1
                End If
            End If

            If String.Equals(Environment.GetEnvironmentVariable("FFF_TEST_SELECT_FIRST_DISPLAY"),
                             "1", StringComparison.Ordinal) Then
                Dim 框 = 收集选择框(页.内容根面板).FirstOrDefault()
                If 框 Is Nothing OrElse 框.Items.Count = 0 Then
                    Console.WriteLine("高级页：没有可选择的显示器")
                    失败 += 1
                Else
                    框.SelectedIndex = 0
                    页.初始化页面()
                    Dim 选择后开关 = 收集开关(页.内容根面板)
                    Console.WriteLine("高级页：选择显示器后开关数=" &
                                     选择后开关.Count.ToString() & "，启用=" &
                                     String.Join(",", 选择后开关.Select(Function(项) 项.Enabled.ToString())))
                    If 选择后开关.Count = 0 OrElse Not 选择后开关.Any(Function(项) 项.Enabled) Then
                        Console.WriteLine("高级页：选择显示器后开关仍未启用")
                        失败 += 1
                    End If
                End If
            End If

            If String.Equals(Environment.GetEnvironmentVariable("FFF_TEST_TOGGLE_TVLED"),
                             "1", StringComparison.Ordinal) Then
                Dim 原因 As String = Nothing
                Dim 当前项 = 页面模块.读取扩展设置(原因)
                Dim TVLED项 = 当前项.FirstOrDefault(
                    Function(项) String.Equals(项.标识, "dv.tvled_experimental",
                                               StringComparison.Ordinal))
                If String.IsNullOrEmpty(TVLED项.标识) Then
                    Console.WriteLine("高级页：模块没有 TV-led 实验项")
                    失败 += 1
                ElseIf Not TVLED项.启用 Then
                    Console.WriteLine("高级页：TV-led 项未启用，跳过切换（当前显示器未声明杜比视界）")
                Else
                    Console.WriteLine("高级页：TV-led 项说明=" & TVLED项.说明)
                    If Not 页面模块.设置扩展开关(TVLED项.标识, True, 原因) Then
                        Console.WriteLine("高级页：打开 TV-led 实验项失败 " & If(原因, ""))
                        失败 += 1
                    Else
                        Dim 打开后 = 页面模块.读取扩展设置(原因).FirstOrDefault(
                            Function(项) String.Equals(项.标识, "dv.tvled_experimental",
                                                       StringComparison.Ordinal))
                        If String.IsNullOrEmpty(打开后.标识) Then
                            Console.WriteLine("高级页：打开 TV-led 后读不到设置项")
                            失败 += 1
                        ElseIf 打开后.值 Then
                            Console.WriteLine("高级页：TV-led 实验项开关通过")
                            Console.WriteLine("高级页：TV-led 打开后说明=" & 打开后.说明)
                            If TVLED项.说明.Contains("警告") AndAlso
                               Not 打开后.说明.Contains("警告") Then
                                Console.WriteLine("高级页：TV-led 不符合条件但没有保留警告")
                                失败 += 1
                            End If
                            If Not 页面模块.设置扩展开关(TVLED项.标识, False, 原因) Then
                                Console.WriteLine("高级页：关闭 TV-led 实验项失败 " & If(原因, ""))
                                失败 += 1
                            End If
                        Else
                            Console.WriteLine("高级页：TV-led 项没有保持开启，说明=" & 打开后.说明)
                            失败 += 1
                        End If
                    End If
                End If
            End If
        End If
        Return 失败
    End Function

    Private Function 运行布局回归() As Integer
        Dim 失败 As Integer = 0
        Dim 长说明 = New String("长"c, 600)
        Dim 项列表 As New List(Of 外部设置项) From {
            New 外部设置项 With {
                .标识 = "layout.choice",
                .标题 = "输出显示器",
                .说明 = "先选择要绑定的显示器；选择后下面的输出开关才会可用。",
                .类型 = 1UI,
                .选择索引 = 0,
                .选项 = New String() {"显示器 A（杜比视界）", "显示器 B（无杜比视界）"},
                .启用 = True
            },
            New 外部设置项 With {
                .标识 = "layout.choice2",
                .标题 = "第二输出显示器",
                .说明 = "用于验证同一页所有下拉框使用同一个统一高度。",
                .类型 = 1UI,
                .选择索引 = 0,
                .选项 = New String() {"显示器 C", "显示器 D"},
                .启用 = True
            },
            New 外部设置项 With {
                .标识 = "layout.toggle1",
                .标题 = "杜比视界输出（所有内容）",
                .说明 = 长说明,
                .类型 = 0UI,
                .值 = False,
                .启用 = True
            },
            New 外部设置项 With {
                .标识 = "layout.toggle2",
                .标题 = "TV-led 输出（实验性）",
                .说明 = "实验性入口：打开会关闭普通杜比视界输出；当前版本尚未接入 tunnel 输出。",
                .类型 = 0UI,
                .值 = False,
                .启用 = True
            },
            New 外部设置项 With {
                .标识 = "layout.status",
                .标题 = "当前 HDMI 输出状态",
                .说明 = 长说明 & "。状态尾部",
                .类型 = 2UI,
                .启用 = True
            }
        }

        Using 页 As New Form设置_高级()
            页.ClientSize = New Size(608, 432)
            页.Font = New Font("Microsoft YaHei UI", 10.0F)
            页.StartPosition = FormStartPosition.Manual
            页.Location = New Point(-3000, -3000)
            页.ShowInTaskbar = False
            页.渲染测试项(项列表)
            页.Show()
            Application.DoEvents()
            反复布局(页)
            失败 += 检查布局(页, 项列表, 长说明, "10pt")
            页.Hide()
        End Using

        ' 放大字体近似高 DPI：如果还有固定行高/固定说明高度，这里会直接暴露。
        Using 页 As New Form设置_高级()
            页.ClientSize = New Size(608, 432)
            页.Font = New Font("Microsoft YaHei UI", 15.0F)
            页.StartPosition = FormStartPosition.Manual
            页.Location = New Point(-3000, -3000)
            页.ShowInTaskbar = False
            页.渲染测试项(项列表)
            页.Show()
            Application.DoEvents()
            反复布局(页)
            失败 += 检查布局(页, 项列表, 长说明, "15pt")
            页.Hide()
        End Using

        Console.WriteLine("高级页布局：" & If(失败 = 0, "通过", 失败.ToString() & " 项失败"))
        Return 失败
    End Function

    Private Sub 反复布局(页 As Form设置_高级)
        For i = 1 To 6
            页.PerformLayout()
            For Each 行 In 页.取行面板()
                行.PerformLayout()
            Next
            Application.DoEvents()
        Next
    End Sub

    Private Function 检查布局(页 As Form设置_高级,
                              项列表 As IReadOnlyList(Of 外部设置项),
                              长说明 As String,
                              场景 As String) As Integer
        Dim 失败 As Integer = 0
        Dim 行列表 = 页.取行面板()
        If 行列表.Count <> 项列表.Count Then
            Console.WriteLine($"高级页布局[{场景}]：期望 {项列表.Count} 行，实际 {行列表.Count}")
            失败 += 1
        End If

        Dim 根 = 页.内容根面板
        If 根.HorizontalScrollOffset <> 0 Then
            Console.WriteLine($"高级页布局[{场景}]：出现水平滚动 {根.HorizontalScrollOffset}")
            失败 += 1
        End If

        Dim 上次底 As Integer = -1
        Dim 排序行 = 行列表.OrderBy(Function(行) 行.Top).ToArray()
        For i = 0 To 行列表.Count - 1
            If i >= 排序行.Length OrElse 行列表(i) IsNot 排序行(i) Then
                Console.WriteLine($"高级页布局[{场景}]：行顺序与模块顺序不一致（第 {i} 行）")
                失败 += 1
                Exit For
            End If
        Next
        For Each 行 In 排序行
            If Not 行.AutoSize Then
                Console.WriteLine($"高级页布局[{场景}]：行未启用 AutoSize")
                失败 += 1
            End If
            If 行.Dock <> DockStyle.Top Then
                Console.WriteLine($"高级页布局[{场景}]：行未 Dock.Top")
                失败 += 1
            End If
            If 上次底 >= 0 AndAlso 行.Top < 上次底 - 1 Then
                Console.WriteLine($"高级页布局[{场景}]：行与上一行重叠 top={行.Top} prevBottom={上次底}")
                失败 += 1
            End If
            上次底 = 行.Bottom

            Dim 行需要 = 行.GetPreferredSize(New Size(行.ClientSize.Width, 0))
            If 行.Height + 2 < 行需要.Height Then
                Console.WriteLine($"高级页布局[{场景}]：行高被裁 height={行.Height} preferred={行需要.Height}")
                失败 += 1
            End If

            For Each 子 As Control In 行.Controls
                If 子.Dock = DockStyle.None Then
                    Console.WriteLine($"高级页布局[{场景}]：{子.GetType().Name} 未 Dock")
                    失败 += 1
                End If
            Next

            For Each 标签 In 收集标签(行)
                If Not 标签.AutoSize Then
                    Console.WriteLine($"高级页布局[{场景}]：HtmlColorLabel 未启用 AutoSize")
                    失败 += 1
                End If
                Dim 标签需要 = 标签.GetPreferredSize(New Size(标签.Width, 0))
                If 标签.Height + 2 < 标签需要.Height Then
                    Console.WriteLine($"高级页布局[{场景}]：文字被裁 width={标签.Width} " &
                                      $"height={标签.Height} preferred={标签需要.Height} " &
                                      $"text={标签.Text}")
                    失败 += 1
                End If
                If 标签.Width < 200 Then
                    Console.WriteLine($"高级页布局[{场景}]：文字宽度异常 {标签.Width}")
                    失败 += 1
                End If
            Next

            Dim 可见子 = 行.Controls.Cast(Of Control)().
                Where(Function(子) 子.Visible).
                OrderBy(Function(子) 子.Top).
                ToArray()
            For i = 1 To 可见子.Length - 1
                If 可见子(i - 1).Bottom > 可见子(i).Top + 1 Then
                    Console.WriteLine($"高级页布局[{场景}]：行内控件重叠 " &
                                      $"{可见子(i - 1).GetType().Name}.Bottom={可见子(i - 1).Bottom} " &
                                      $"{可见子(i).GetType().Name}.Top={可见子(i).Top}")
                    失败 += 1
                End If
            Next
        Next

        Dim 全部文本 = 收集文本(根)
        For Each 项 In 项列表
            If Not 全部文本.Contains(项.标题) Then
                Console.WriteLine($"高级页布局[{场景}]：缺少标题 {项.标题}")
                失败 += 1
            End If
            If Not String.IsNullOrWhiteSpace(项.说明) AndAlso Not 全部文本.Contains(项.说明) Then
                Console.WriteLine($"高级页布局[{场景}]：缺少说明 {项.标题}")
                失败 += 1
            End If
        Next
        If Not 全部文本.Contains(长说明) Then
            Console.WriteLine($"高级页布局[{场景}]：超长说明没有完整进入文本")
            失败 += 1
        End If

        Dim 框列表 = 收集选择框(根)
        If 框列表.Count <> 2 Then
            Console.WriteLine($"高级页布局[{场景}]：下拉框数量 {框列表.Count}，期望 2")
            失败 += 1
        Else
            Dim 统一高度 = 框列表(0).Height
            For Each 框 In 框列表
                If 框.Height <> 统一高度 Then
                    Console.WriteLine($"高级页布局[{场景}]：下拉框高度不一致 " &
                                      $"{框.Height} != {统一高度}")
                    失败 += 1
                End If
                If 框.Height < 框.Font.Height Then
                    Console.WriteLine($"高级页布局[{场景}]：下拉框低于字体高度")
                    失败 += 1
                End If
                If 框.Width < 200 Then
                    Console.WriteLine($"高级页布局[{场景}]：下拉框宽度异常 {框.Width}")
                    失败 += 1
                End If
            Next
        End If

        Return 失败
    End Function

    Private Function 收集标签(根 As Control) As List(Of LakeUI.HtmlColorLabel)
        Dim 结果 As New List(Of LakeUI.HtmlColorLabel)()
        For Each 子 As Control In 根.Controls
            If TypeOf 子 Is LakeUI.HtmlColorLabel Then
                结果.Add(DirectCast(子, LakeUI.HtmlColorLabel))
            End If
            结果.AddRange(收集标签(子))
        Next
        Return 结果
    End Function

    Private Function 收集开关(根 As Control) As List(Of LakeUI.ModernCheckBox)
        Dim 结果 As New List(Of LakeUI.ModernCheckBox)()
        For Each 子 As Control In 根.Controls
            If TypeOf 子 Is LakeUI.ModernCheckBox Then
                结果.Add(DirectCast(子, LakeUI.ModernCheckBox))
            End If
            结果.AddRange(收集开关(子))
        Next
        Return 结果
    End Function

    Private Function 收集选择框(根 As Control) As List(Of LakeUI.ModernComboBox)
        Dim 结果 As New List(Of LakeUI.ModernComboBox)()
        For Each 子 As Control In 根.Controls
            If TypeOf 子 Is LakeUI.ModernComboBox Then
                结果.Add(DirectCast(子, LakeUI.ModernComboBox))
            End If
            结果.AddRange(收集选择框(子))
        Next
        Return 结果
    End Function

    Private Function 收集文本(根 As Control) As String
        Dim 文本 As New StringBuilder()
        For Each 子 As Control In 根.Controls
            文本.AppendLine(子.Text)
            If TypeOf 子 Is LakeUI.ModernComboBox Then
                Dim 框 = DirectCast(子, LakeUI.ModernComboBox)
                文本.AppendLine(框.PrefixText)
                For Each 项 In 框.Items
                    文本.AppendLine(If(项?.ToString(), ""))
                Next
            End If
            文本.AppendLine(收集文本(子))
        Next
        Return 文本.ToString()
    End Function
End Module
