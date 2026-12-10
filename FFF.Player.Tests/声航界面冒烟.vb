Imports FFF.Player
Imports System.Drawing
Imports System.Drawing.Imaging
Imports System.IO
Imports System.Windows.Forms

''' <summary>声航窗口的离屏冒烟：不接播放器，只验证窗口能构建、舞台能绘制、增益控件按路由禁用。</summary>
Friend Module 声航界面冒烟
    Friend Function 运行() As Integer
        Dim 失败 As Integer = 0
        Dim 场景 As New 声航场景 With {.路由 = 声航路由.内核原生}
        场景.源列表.Add(New 声航源 With {
            .标识 = 1UI, .类型 = 声航源类型.对象, .声道数 = 1UI,
            .方位角 = 30.0F, .仰角 = 10.0F, .增益Db = 0.0F, .极坐标 = True
        })
        场景.源列表.Add(New 声航源 With {
            .标识 = 2UI, .类型 = 声航源类型.声床, .声道数 = 6UI,
            .方位角 = 0.0F, .仰角 = 0.0F, .增益Db = 0.0F, .极坐标 = True
        })

        Dim 已应用标识 As UInteger = 0UI
        Dim 已应用增益 As Single = 0.0F
        Using 窗口 As New Form声航(Function() 场景,
            Sub(标识, 增益)
                已应用标识 = 标识
                已应用增益 = 增益
            End Sub)
            窗口.StartPosition = FormStartPosition.Manual
            窗口.Location = New Point(-32000, -32000)
            窗口.Size = New Size(980, 640)
            窗口.Show()
            Application.DoEvents()
            窗口.刷新场景()
            Application.DoEvents()

            If 窗口.Controls.Count < 3 Then
                Console.WriteLine("FAIL 声航窗口缺少舞台/侧栏/状态栏")
                失败 += 1
            End If
            If 窗口.元素列表 Is Nothing OrElse 窗口.元素列表.Items.Count <> 2 Then
                Console.WriteLine("FAIL 元素列表没有渲染两个场景源")
                失败 += 1
            End If
            If Not 窗口.增益条.Enabled Then
                Console.WriteLine("FAIL 内核原生对象态应允许增益")
                失败 += 1
            End If

            窗口.元素列表.SelectedIndex = 0
            窗口.增益条.Value = 30
            窗口.提交增益(Nothing, EventArgs.Empty)
            If 已应用标识 <> 1UI OrElse Math.Abs(已应用增益 - 3.0F) > 0.01F Then
                Console.WriteLine($"FAIL 增益提交 id={已应用标识} gain={已应用增益}")
                失败 += 1
            End If

            Dim 图 As New Bitmap(980, 640)
            窗口.DrawToBitmap(图, New Rectangle(0, 0, 980, 640))
            Dim 路径 = Path.Combine(AppContext.BaseDirectory, "soundscape-ui.png")
            图.Save(路径, ImageFormat.Png)
            图.Dispose()
            Console.WriteLine($"声航界面截图：{路径}")
        End Using

        Dim 模块场景 As New 声航场景 With {.路由 = 声航路由.模块授权}
        模块场景.源列表.Add(New 声航源 With {
            .标识 = 7UI, .类型 = 声航源类型.对象, .声道数 = 1UI,
            .方位角 = -20.0F, .仰角 = 0.0F, .极坐标 = True
        })
        Using 模块窗口 As New Form声航(Function() 模块场景, Sub(标识, 增益) 失败 += 1)
            模块窗口.StartPosition = FormStartPosition.Manual
            模块窗口.Location = New Point(-32000, -32000)
            模块窗口.Show()
            Application.DoEvents()
            模块窗口.刷新场景()
            Application.DoEvents()
            If 模块窗口.增益条.Enabled Then
                Console.WriteLine("FAIL 模块授权态不应允许内核改增益")
                失败 += 1
            End If
            If 模块窗口.元素列表.Items.Count <> 1 Then
                Console.WriteLine("FAIL 模块授权态没有显示只读场景源")
                失败 += 1
            End If
        End Using

        Dim 锁定场景 As New 声航场景 With {.路由 = 声航路由.锁定}
        Using 锁定窗口 As New Form声航(Function() 锁定场景, Sub(标识, 增益) 失败 += 1)
            锁定窗口.StartPosition = FormStartPosition.Manual
            锁定窗口.Location = New Point(-32000, -32000)
            锁定窗口.Show()
            Application.DoEvents()
            锁定窗口.刷新场景()
            Application.DoEvents()
            If 锁定窗口.增益条.Enabled Then
                Console.WriteLine("FAIL 锁定态不应允许改增益")
                失败 += 1
            End If
            If 锁定窗口.元素列表.Items.Count <> 0 Then
                Console.WriteLine("FAIL 锁定态不应伪造场景源")
                失败 += 1
            End If
        End Using

        If 失败 = 0 Then
            Console.WriteLine("PASS 声航界面构建、舞台绘制、IAMF 增益提交")
            Return 0
        End If
        Console.WriteLine($"FAIL 声航界面 {失败} 项")
        Return 1
    End Function
End Module
