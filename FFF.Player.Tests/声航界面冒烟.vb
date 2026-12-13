Imports FFF.Player
Imports System.Drawing
Imports System.Drawing.Imaging
Imports System.IO
Imports System.Runtime.InteropServices
Imports System.Text
Imports System.Text.Json
Imports System.Threading
Imports System.Windows.Forms

''' <summary>声航窗口的离屏冒烟：不接播放器，只验证窗口能构建、舞台能绘制、增益控件按路由禁用。</summary>
Friend Module 声航界面冒烟
    <DllImport("user32.dll")>
    Private Function SetForegroundWindow(hWnd As IntPtr) As Boolean
    End Function

    Friend Function 运行() As Integer
        Dim 失败 As Integer = 0
        ' 与播放器一致：按 PerMonitorV2 建窗，否则 150% 缩放下窗口与截图都会错位。
        Application.SetHighDpiMode(HighDpiMode.PerMonitorV2)
        AddHandler Application.ThreadException,
            Sub(sender, e)
                Console.WriteLine("THREAD-EX: " & e.Exception.ToString())
                失败 += 1
            End Sub
        Application.SetUnhandledExceptionMode(UnhandledExceptionMode.CatchException)
        ' 测试进程不跑 Application.Run；手动装同步上下文，LakeUI 的 PrecisionTimer 才会走异步 Join。
        SynchronizationContext.SetSynchronizationContext(New WindowsFormsSynchronizationContext())
        ' LakeUI 控件走 GPU 绘制；测试进程没有 MyApplication_Startup，先手动选定后端。
        Try
            LakeUI.GlobalOptions.SetRenderBackendAsync(LakeUI.RenderBackend.Direct3D11).
                GetAwaiter().GetResult()
        Catch ex As Exception
            Console.WriteLine($"WARN LakeUI 后端初始化失败：{ex.Message}")
        End Try
        ' 托管结构与 C 侧 FFF3FPSpatialRenderConfig/Capabilities/Meter 必须逐字节一致。
        If Marshal.SizeOf(Of 原生空间渲染配置)() <> 80 Then
            Console.WriteLine($"FAIL 原生空间渲染配置大小 {Marshal.SizeOf(Of 原生空间渲染配置)()} != 80")
            失败 += 1
        End If
        If Marshal.SizeOf(Of 原生空间渲染能力)() <> 80 Then
            Console.WriteLine($"FAIL 原生空间渲染能力大小 {Marshal.SizeOf(Of 原生空间渲染能力)()} != 80")
            失败 += 1
        End If
        If Marshal.SizeOf(Of 原生空间渲染电平)() <> 132 Then
            Console.WriteLine($"FAIL 原生空间渲染电平大小 {Marshal.SizeOf(Of 原生空间渲染电平)()} != 132")
            失败 += 1
        End If
        If Marshal.SizeOf(Of 原生空间元素电平)() <> 44 Then
            Console.WriteLine($"FAIL 原生空间元素电平大小 {Marshal.SizeOf(Of 原生空间元素电平)()} != 44")
            失败 += 1
        End If
        If Marshal.SizeOf(Of 原生空间响度电平)() <> 52 Then
            Console.WriteLine($"FAIL 原生空间响度电平大小 {Marshal.SizeOf(Of 原生空间响度电平)()} != 52")
            失败 += 1
        End If
        If Marshal.SizeOf(Of 原生空间元素响度)() <> 40 Then
            Console.WriteLine($"FAIL 原生空间元素响度大小 {Marshal.SizeOf(Of 原生空间元素响度)()} != 40")
            失败 += 1
        End If
        ' 布局表必须由 native 导出；UI 只按名称/角度消费，不再另建一套几何。
        Dim 布局读取器 As New 声航场景读取器(Function() DirectCast(Nothing, 播放器原生句柄))
        Dim 原生714 = 布局读取器.读取扬声器布局(12UI)
        If 原生714 Is Nothing OrElse 原生714.Count <> 12 OrElse
            原生714(8).名称 <> "TFL" OrElse Not 原生714(8).高度层 OrElse
            Math.Abs(原生714(8).仰角 - 45.0F) > 0.1F Then
            Console.WriteLine($"FAIL native 7.1.4 布局读取 {If(原生714 Is Nothing, -1, 原生714.Count)}")
            失败 += 1
        End If
        Dim 原生51 = 布局读取器.读取扬声器布局(6UI)
        If 原生51 Is Nothing OrElse 原生51.Count <> 6 OrElse
            Math.Abs(原生51(4).方位角 + 115.0F) > 0.1F Then
            Console.WriteLine("FAIL native 5.1 布局读取")
            失败 += 1
        End If
        If Marshal.SizeOf(Of 原生Iamf呈现)() <> 32 Then
            Console.WriteLine($"FAIL 原生Iamf呈现大小 {Marshal.SizeOf(Of 原生Iamf呈现)()} != 32")
            失败 += 1
        End If
        If Marshal.SizeOf(Of 原生扬声器校准)() <> 36 Then
            Console.WriteLine($"FAIL 原生扬声器校准大小 {Marshal.SizeOf(Of 原生扬声器校准)()} != 36")
            失败 += 1
        End If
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
            窗口.Location = New Point(0, 0)
            窗口.TopMost = True
            窗口.Size = New Size(980, 640)
            窗口.Show()
            For i = 1 To 40
                Application.DoEvents()
                If LakeUI.GlobalOptions.ActiveBackend.HasValue Then Exit For
                Thread.Sleep(100)
            Next
            Application.DoEvents()
            窗口.刷新场景()
            Application.DoEvents()

            ' 3D 舞台是纯 GDI+ 自绘，DrawToBitmap 不受宿主窗口遮挡影响。
            Dim 舞台 = 窗口.场景页控件.舞台
            If 舞台 IsNot Nothing AndAlso 舞台.Width > 0 AndAlso 舞台.Height > 0 Then
                Dim 舞台图 As New Bitmap(舞台.Width, 舞台.Height)
                舞台.DrawToBitmap(舞台图, New Rectangle(0, 0, 舞台.Width, 舞台.Height))
                Dim 舞台路径 = Path.Combine(AppContext.BaseDirectory, "soundscape-stage-3d.png")
                舞台图.Save(舞台路径, ImageFormat.Png)
                Console.WriteLine($"3D 舞台截图：{舞台路径}")
                舞台.设置视图(声航视图模式.平面)
                舞台.DrawToBitmap(舞台图, New Rectangle(0, 0, 舞台.Width, 舞台.Height))
                Dim 平面路径 = Path.Combine(AppContext.BaseDirectory, "soundscape-stage-2d.png")
                舞台图.Save(平面路径, ImageFormat.Png)
                舞台.设置视图(声航视图模式.三维)
                舞台图.Dispose()
                Console.WriteLine($"平面舞台截图：{平面路径}")

                Dim 页面 = 窗口.场景页控件
                If 页面.Width > 0 AndAlso 页面.Height > 0 Then
                    Dim 页面图 As New Bitmap(页面.Width, 页面.Height)
                    页面.DrawToBitmap(页面图, New Rectangle(0, 0, 页面.Width, 页面.Height))
                    Dim 页面路径 = Path.Combine(AppContext.BaseDirectory, "soundscape-page-3d.png")
                    页面图.Save(页面路径, ImageFormat.Png)
                    页面图.Dispose()
                    Console.WriteLine($"3D 场景页截图：{页面路径}")
                End If
            Else
                Console.WriteLine("FAIL 场景页没有可截图的 3D 舞台")
                失败 += 1
            End If

            Dim 选项卡 = 窗口.Controls.OfType(Of LakeUI.ModernTabControl)().FirstOrDefault()
            If 选项卡 Is Nothing OrElse 选项卡.Items.Count <> 2 Then
                Console.WriteLine("FAIL 声航窗口缺少场景/渲染两页")
                失败 += 1
            End If
            If 窗口.渲染页控件 Is Nothing Then
                Console.WriteLine("FAIL 声航窗口没有渲染页控件")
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
            窗口.增益条.Value = 3.0R
            窗口.提交增益(Nothing, EventArgs.Empty)
            If 已应用标识 <> 1UI OrElse Math.Abs(已应用增益 - 3.0F) > 0.01F Then
                Console.WriteLine($"FAIL 增益提交 id={已应用标识} gain={已应用增益}")
                失败 += 1
            End If

            Dim 图 As New Bitmap(窗口.ClientSize.Width, 窗口.ClientSize.Height)
            Using g = Graphics.FromImage(图)
                g.CopyFromScreen(窗口.PointToScreen(Point.Empty), Point.Empty, 窗口.ClientSize)
            End Using
            Dim 路径 = Path.Combine(AppContext.BaseDirectory, "soundscape-ui.png")
            图.Save(路径, ImageFormat.Png)
            图.Dispose()
            Console.WriteLine($"声航界面截图：{路径}")
            窗口.Close()
            Application.DoEvents()
            Thread.Sleep(50)
            Application.DoEvents()
        End Using

        ' 7.1.4 只验证几何：12 路声床 + 两个位于不同高度的对象，不依赖真实 12ch 端点。
        Dim 场景714 As New 声航场景 With {.路由 = 声航路由.内核原生}
        场景714.源列表.Add(New 声航源 With {
            .标识 = 10UI, .类型 = 声航源类型.声床, .声道数 = 12UI,
            .方位角 = 0.0F, .仰角 = 0.0F, .极坐标 = True
        })
        场景714.源列表.Add(New 声航源 With {
            .标识 = 11UI, .类型 = 声航源类型.对象, .声道数 = 1UI,
            .方位角 = -40.0F, .仰角 = 25.0F, .增益Db = -3.0F, .极坐标 = True
        })
        场景714.源列表.Add(New 声航源 With {
            .标识 = 12UI, .类型 = 声航源类型.对象, .声道数 = 1UI,
            .方位角 = 120.0F, .仰角 = 12.0F, .增益Db = -6.0F, .极坐标 = True
        })
        If 原生714 IsNot Nothing Then 场景714.扬声器列表.AddRange(原生714)
        ' 布局几何必须与 native SpeakerPosition(id, layout) 一致：
        ' 7.1.4 后环绕 135°、顶环 45°；5.1 后环绕 115°。
        Dim 快照714 As New 声航监听快照 With {.programmeChannels = 12UI, .channels = 2UI}
        Dim 槽714 = 声航扬声器布局.生成(0UI, 12, 场景714, 快照714)
        If 槽714.Count <> 12 Then
            Console.WriteLine($"FAIL 7.1.4 布局槽数 {槽714.Count} != 12")
            失败 += 1
        Else
            If 槽714(4).名称 <> "BL" OrElse Math.Abs(槽714(4).角度 + 135.0F) > 0.1F Then
                Console.WriteLine($"FAIL 7.1.4 BL={槽714(4).名称} {槽714(4).角度}")
                失败 += 1
            End If
            If 槽714(8).名称 <> "TFL" OrElse Math.Abs(槽714(8).角度 + 45.0F) > 0.1F OrElse
                Not 槽714(8).高度层 Then
                Console.WriteLine($"FAIL 7.1.4 TFL={槽714(8).名称} {槽714(8).角度}")
                失败 += 1
            End If
        End If
        Dim 场景51 As New 声航场景 With {.路由 = 声航路由.内核原生}
        场景51.源列表.Add(New 声航源 With {
            .标识 = 20UI, .类型 = 声航源类型.声床, .声道数 = 6UI, .极坐标 = True
        })
        If 原生51 IsNot Nothing Then 场景51.扬声器列表.AddRange(原生51)
        Dim 快照51 As New 声航监听快照 With {.programmeChannels = 6UI, .channels = 2UI}
        Dim 槽51 = 声航扬声器布局.生成(&H3FUI, 6, 场景51, 快照51)
        If 槽51.Count <> 6 OrElse Math.Abs(槽51(4).角度 + 115.0F) > 0.1F Then
            Console.WriteLine($"FAIL 5.1 BL 几何 {槽51.Count} {If(槽51.Count > 4, 槽51(4).角度, 0)}")
            失败 += 1
        End If
        Using 窗口714 As New Form声航(Function() 场景714, Sub(标识, 增益) 失败 += 1)
            窗口714.StartPosition = FormStartPosition.Manual
            窗口714.Location = New Point(-32000, -32000)
            窗口714.Size = New Size(980, 640)
            窗口714.Show()
            Application.DoEvents()
            窗口714.刷新场景()
            Application.DoEvents()
            Dim 舞台714 = 窗口714.场景页控件.舞台
            If 舞台714 IsNot Nothing AndAlso 舞台714.Width > 0 AndAlso 舞台714.Height > 0 Then
                Dim 图714 As New Bitmap(舞台714.Width, 舞台714.Height)
                舞台714.DrawToBitmap(图714, New Rectangle(0, 0, 舞台714.Width, 舞台714.Height))
                Dim 路径714 = Path.Combine(AppContext.BaseDirectory, "soundscape-stage-714.png")
                图714.Save(路径714, ImageFormat.Png)
                图714.Dispose()
                Console.WriteLine($"7.1.4 舞台截图：{路径714}")
                Dim 页面714 = 窗口714.场景页控件
                If 页面714.Width > 0 AndAlso 页面714.Height > 0 Then
                    Dim 页面图714 As New Bitmap(页面714.Width, 页面714.Height)
                    页面714.DrawToBitmap(页面图714, New Rectangle(0, 0, 页面714.Width, 页面714.Height))
                    Dim 页面路径714 = Path.Combine(AppContext.BaseDirectory, "soundscape-page-714.png")
                    页面图714.Save(页面路径714, ImageFormat.Png)
                    页面图714.Dispose()
                    Console.WriteLine($"7.1.4 场景页截图：{页面路径714}")
                End If
            Else
                Console.WriteLine("FAIL 7.1.4 场景没有可截图的 3D 舞台")
                失败 += 1
            End If
            窗口714.Close()
            Application.DoEvents()
            Thread.Sleep(50)
            Application.DoEvents()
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
            模块窗口.Close()
            Application.DoEvents()
            Thread.Sleep(50)
            Application.DoEvents()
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
            锁定窗口.Close()
            Application.DoEvents()
            Thread.Sleep(50)
            Application.DoEvents()
        End Using

        ' 渲染页：能力位控制可用性，提交走注入的写入委托，不依赖原生会话。
        Dim 假配置 As New 声航渲染配置 With {
            .声床策略 = 声航声床策略.自动, .HOA最大阶数 = 2UI,
            .对象宽度缩放 = 1.0F, .对象扩散缩放 = 1.0F,
            .低音管理 = False, .低音分频Hz = 80.0F, .低音增益Db = 0.0F,
            .限幅 = False, .限幅阈值Db = -1.0F, .限幅释放Ms = 120.0F
        }
        Dim 写回 As 声航渲染配置 = Nothing
        Try
            Dim JSON选项 As New JsonSerializerOptions With {.IncludeFields = True}
            Dim JSON文本 = JsonSerializer.Serialize(假配置, JSON选项)
            Dim 回读 = JsonSerializer.Deserialize(Of 声航渲染配置)(JSON文本, JSON选项)
            If 回读 Is Nothing OrElse 回读.声床策略 <> 假配置.声床策略 OrElse
                回读.对象宽度缩放 <> 假配置.对象宽度缩放 Then
                Console.WriteLine("FAIL 渲染配置 JSON 往返失败")
                失败 += 1
            End If
        Catch ex As Exception
            Console.WriteLine($"FAIL 渲染配置 JSON 往返异常：{ex.Message}")
            失败 += 1
        End Try
        Dim 假能力 As New 声航渲染能力 With {
            .可用 = True, .耳机 = True, .低音管理 = True,
            .限幅 = True, .HRTF = True, .HRTF个性化 = True,
            .声床策略 = True, .HOA = True, .对象宽度 = True,
            .对象扩散 = True, .电平表 = True, .单声道检查 = True,
            .响度 = True,
            .输出声道数 = 2UI, .渲染声道数 = 12UI, .采样率 = 48000UI
        }
        Dim 假电平 As New 声航渲染电平 With {
            .可用 = True, .声道数 = 2UI, .削波计数 = 3UI,
            .输入峰值 = 1.0F, .输出峰值 = 0.5F, .输出Rms = 0.35F,
            .限幅衰减Db = 6.0F, .LFE峰值 = 0.1F
        }
        假电平.声道峰值.Add(0.5F)
        假电平.声道峰值.Add(0.4F)
        Dim 假元素 As New 声航元素电平 With {
            .标识 = 1UI, .类型 = 1UI, .声道数 = 1UI,
            .静音 = False, .独奏 = False, .增量Db = 0.0F,
            .峰值 = 0.5F, .Rms = 0.25F
        }
        Dim 假元素列表 As New List(Of 声航元素电平) From {假元素}
        Dim 假元素响度 As New 声航元素响度 With {
            .可用 = True, .有效 = True, .声道数 = 1UI, .块数 = 8UI,
            .瞬时Lufs = -20.0F, .综合Lufs = -22.0F, .真峰值Dbtp = -1.0F
        }
        Dim 假呈现列表 As New List(Of 声航Iamf呈现) From {
            New 声航Iamf呈现 With {.标识 = 10UI, .元素数 = 2UI, .当前 = True},
            New 声航Iamf呈现 With {.标识 = 20UI, .元素数 = 1UI, .当前 = False}
        }
        Dim 假校准列表 As New List(Of 声航扬声器校准) From {
            New 声航扬声器校准 With {.标识 = 1UI, .启用 = True, .微调Db = -3.0F, .延迟Ms = 2.0F, .低音送出 = True},
            New 声航扬声器校准 With {.标识 = 2UI, .启用 = True, .微调Db = -4.0F, .延迟Ms = 2.2F, .低音送出 = True}
        }
        Dim 假响度 As New 声航响度电平 With {
            .可用 = True, .有效 = True, .声道数 = 2UI, .块数 = 8UI,
            .瞬时Lufs = -20.0F, .短时Lufs = -21.0F, .综合Lufs = -22.0F,
            .响度范围Lu = 4.5F, .真峰值Dbtp = -1.0F,
            .最大真峰值Dbtp = -0.5F, .样本峰值Dbfs = -1.2F
        }
        Dim 监听标识 As UInteger = 0UI
        Dim 监听静音 As Boolean = False
        Dim 监听独奏 As Boolean = False
        Dim 假渲染 As New 声航渲染接口 With {
            .读取配置 = Function() 假配置.复制(),
            .读取能力 = Function() 假能力,
            .读取电平 = Function() 假电平.复制(),
            .重置电平 = Function() True,
            .读取元素电平 = Function() 假元素列表,
            .读取元素响度 = Function(标识) If(标识 = 1UI, 假元素响度, Nothing),
            .读取Iamf呈现 = Function() 假呈现列表,
            .选择Iamf呈现 = Function(标识) True,
            .读取扬声器校准 = Function() 假校准列表,
            .写入扬声器校准 = Function(值) True,
            .重置扬声器校准 = Function() True,
            .扬声器测试 = Function(标识, 模式, 电平, 启用) True,
            .读取响度 = Function() 假响度,
            .重置响度 = Function() True,
            .设置元素静音 = Function(标识, 静音)
                                 监听标识 = 标识
                                 监听静音 = 静音
                                 假元素.静音 = 静音
                                 Return True
                             End Function,
            .设置元素独奏 = Function(标识, 独奏)
                                 监听标识 = 标识
                                 监听独奏 = 独奏
                                 假元素.独奏 = 独奏
                                 Return True
                             End Function,
            .清除元素独奏 = Function() True,
            .写入配置 = Function(值)
                            写回 = 值.复制()
                            Return True
                        End Function
        }
        Using 监听窗口 As New Form声航(Function() 场景, Sub(标识, 增益) 失败 += 1, 假渲染)
            监听窗口.StartPosition = FormStartPosition.Manual
            监听窗口.Location = New Point(0, 0)
            监听窗口.TopMost = True
            监听窗口.Size = New Size(980, 640)
            监听窗口.Show()
            Application.DoEvents()
            监听窗口.刷新场景()
            监听窗口.元素列表.SelectedIndex = 0
            Application.DoEvents()
            If Not 监听窗口.独奏开关.Enabled OrElse Not 监听窗口.静音开关.Enabled Then
                Console.WriteLine("FAIL 场景页：元素监听能力没有落到 Solo/Mute")
                失败 += 1
            End If
            监听窗口.独奏开关.Checked = True
            Application.DoEvents()
            If 监听标识 <> 1UI OrElse Not 监听独奏 Then
                Console.WriteLine($"FAIL 场景页：Solo 没有提交 id={监听标识} solo={监听独奏}")
                失败 += 1
            End If
            监听窗口.静音开关.Checked = True
            Application.DoEvents()
            If 监听标识 <> 1UI OrElse Not 监听静音 Then
                Console.WriteLine($"FAIL 场景页：Mute 没有提交 id={监听标识} mute={监听静音}")
                失败 += 1
            End If
            If Not 监听窗口.元素电平标签.Text.Contains("dBFS") OrElse
               Not 监听窗口.元素电平标签.Text.Contains("LUFS") Then
                Console.WriteLine($"FAIL 场景页：元素电平/响度没有显示：{监听窗口.元素电平标签.Text}")
                失败 += 1
            End If
            SetForegroundWindow(监听窗口.Handle)
            监听窗口.Activate()
            Application.DoEvents()
            Thread.Sleep(200)
            Dim 监听图 As New Bitmap(监听窗口.ClientSize.Width, 监听窗口.ClientSize.Height)
            Using g = Graphics.FromImage(监听图)
                g.CopyFromScreen(监听窗口.PointToScreen(Point.Empty), Point.Empty, 监听窗口.ClientSize)
            End Using
            Dim 监听路径 = Path.Combine(AppContext.BaseDirectory, "soundscape-monitor.png")
            监听图.Save(监听路径, ImageFormat.Png)
            监听图.Dispose()
            Console.WriteLine($"场景监听截图：{监听路径}")
            监听窗口.Close()
            Application.DoEvents()
            Thread.Sleep(50)
            Application.DoEvents()
        End Using
        Console.WriteLine("UI阶段: 监听窗口已释放")

        Console.WriteLine("UI阶段: 构造渲染窗口")
        Using 渲染窗口 As New Form声航(Function() Nothing,
            Sub(标识, 增益) 失败 += 1, 假渲染)
            渲染窗口.StartPosition = FormStartPosition.Manual
            渲染窗口.Location = New Point(0, 0)
            渲染窗口.TopMost = True
            渲染窗口.Size = New Size(980, 900)
            渲染窗口.Show()
            Application.DoEvents()
            渲染窗口.刷新场景()
            Application.DoEvents()

            If Not 渲染窗口.渲染页控件.低音开关.Enabled Then
                Console.WriteLine("FAIL 渲染页：能力位允许时低音管理应可用")
                失败 += 1
            End If
            If Not 渲染窗口.渲染页控件.限幅开关.Enabled Then
                Console.WriteLine("FAIL 渲染页：能力位允许时限幅应可用")
                失败 += 1
            End If
            If Not 渲染窗口.渲染页控件.主增益.Enabled Then
                Console.WriteLine("FAIL 渲染页：主增益应可用")
                失败 += 1
            End If
            If 渲染窗口.渲染页控件.扬声器选择.Items.Count <> 2 Then
                Console.WriteLine($"FAIL 渲染页：扬声器校准应有 2 项，实际 {渲染窗口.渲染页控件.扬声器选择.Items.Count}")
                失败 += 1
            End If
            If Not 渲染窗口.渲染页控件.声床策略.Enabled OrElse
                Not 渲染窗口.渲染页控件.HOA阶数.Enabled OrElse
                Not 渲染窗口.渲染页控件.单声道检查.Enabled Then
                Console.WriteLine("FAIL 渲染页：路由/HOA/单声道能力位没有落到控件")
                失败 += 1
            End If
            If Not 渲染窗口.渲染页控件.输出电平.Enabled OrElse
                Not 渲染窗口.渲染页控件.重置电平.Enabled Then
                Console.WriteLine("FAIL 渲染页：真实电平能力位没有落到控件")
                失败 += 1
            End If
            If Not 渲染窗口.渲染页控件.瞬时响度.Enabled OrElse
                Not 渲染窗口.渲染页控件.重置响度.Enabled Then
                Console.WriteLine("FAIL 渲染页：响度能力位没有落到控件")
                失败 += 1
            End If
            If Not 渲染窗口.渲染页控件.瞬时响度值.Text.Contains("LUFS") Then
                Console.WriteLine($"FAIL 渲染页：响度没有显示 LUFS：{渲染窗口.渲染页控件.瞬时响度值.Text}")
                失败 += 1
            End If
            If Not 渲染窗口.渲染页控件.端点标签.Text.Contains("48000") Then
                Console.WriteLine($"FAIL 渲染页：端点没有显示采样率：{渲染窗口.渲染页控件.端点标签.Text}")
                失败 += 1
            End If
            If Not 渲染窗口.渲染页控件.输出电平.Text.Contains("dBFS") Then
                Console.WriteLine($"FAIL 渲染页：电平没有显示 dBFS：{渲染窗口.渲染页控件.输出电平.Text}")
                失败 += 1
            End If

            渲染窗口.渲染页控件.声床策略.SelectedIndex = 2
            Application.DoEvents()
            If 写回 Is Nothing OrElse 写回.声床策略 <> 声航声床策略.下混 Then
                Console.WriteLine("FAIL 渲染页：声床策略没有提交")
                失败 += 1
            End If
            渲染窗口.渲染页控件.HOA阶数.SelectedIndex = 2
            Application.DoEvents()
            If 写回 Is Nothing OrElse 写回.HOA最大阶数 <> 1UI Then
                Console.WriteLine("FAIL 渲染页：HOA 阶数没有提交")
                失败 += 1
            End If
            渲染窗口.渲染页控件.单声道检查.Checked = True
            Application.DoEvents()
            If 写回 Is Nothing OrElse Not 写回.单声道检查 Then
                Console.WriteLine("FAIL 渲染页：单声道检查没有提交")
                失败 += 1
            End If
            渲染窗口.渲染页控件.预设.SelectedIndex = 2
            Application.DoEvents()
            If 写回 Is Nothing OrElse Not 写回.低音管理 OrElse Not 写回.限幅 Then
                Console.WriteLine("FAIL 渲染页：电影预设没有提交低音/限幅")
                失败 += 1
            End If

            渲染窗口.渲染页控件.低音开关.Checked = True
            Application.DoEvents()
            If 写回 Is Nothing OrElse Not 写回.低音管理 Then
                Console.WriteLine("FAIL 渲染页：低音管理开关没有提交")
                失败 += 1
            End If
            If 写回 IsNot Nothing AndAlso Math.Abs(写回.低音分频Hz - 80.0F) > 0.5F Then
                Console.WriteLine($"FAIL 渲染页：分频默认值丢失 {写回.低音分频Hz}")
                失败 += 1
            End If

            Dim 渲染选项卡 = 渲染窗口.Controls.OfType(Of LakeUI.ModernTabControl)().First()
            渲染选项卡.SelectedIndex = 1
            For i = 1 To 20
                Application.DoEvents()
                Thread.Sleep(100)
            Next
            SetForegroundWindow(渲染窗口.Handle)
            渲染窗口.Activate()
            渲染窗口.BringToFront()
            Application.DoEvents()
            Thread.Sleep(300)
            Dim 渲染图 As New Bitmap(渲染窗口.ClientSize.Width, 渲染窗口.ClientSize.Height)
            Using g = Graphics.FromImage(渲染图)
                g.CopyFromScreen(渲染窗口.PointToScreen(Point.Empty), Point.Empty, 渲染窗口.ClientSize)
            End Using
            Dim 渲染路径 = Path.Combine(AppContext.BaseDirectory, "soundscape-render.png")
            渲染图.Save(渲染路径, ImageFormat.Png)
            渲染图.Dispose()
            Console.WriteLine($"渲染页截图：{渲染路径}")

            ' 滚到电平卡，确认底部不是空白或控件越界。
            Try
                渲染窗口.渲染页控件.ScrollTo(0, 2200)
                For i = 1 To 10
                    Application.DoEvents()
                    Thread.Sleep(60)
                Next
                SetForegroundWindow(渲染窗口.Handle)
                渲染窗口.Activate()
                Application.DoEvents()
                Thread.Sleep(200)
                Dim 底部图 As New Bitmap(渲染窗口.ClientSize.Width, 渲染窗口.ClientSize.Height)
                Using g = Graphics.FromImage(底部图)
                    g.CopyFromScreen(渲染窗口.PointToScreen(Point.Empty), Point.Empty, 渲染窗口.ClientSize)
                End Using
                Dim 底部路径 = Path.Combine(AppContext.BaseDirectory, "soundscape-render-bottom.png")
                底部图.Save(底部路径, ImageFormat.Png)
                底部图.Dispose()
                Console.WriteLine($"渲染页底部截图：{底部路径}")
            Catch ex As Exception
                Console.WriteLine($"FAIL 渲染页滚动截图：{ex.Message}")
                失败 += 1
            End Try
            渲染窗口.Close()
            Application.DoEvents()
            Thread.Sleep(50)
            Application.DoEvents()
        End Using
        Console.WriteLine("UI阶段: 渲染窗口已释放")

        Dim 无能力 As 声航渲染接口 = Nothing
        Console.WriteLine("UI阶段: 构造旧窗口")
        Using 旧窗口 As New Form声航(Function() Nothing, Sub(标识, 增益) 失败 += 1, 无能力)
            旧窗口.StartPosition = FormStartPosition.Manual
            旧窗口.Location = New Point(-32000, -32000)
            旧窗口.Show()
            Application.DoEvents()
            旧窗口.刷新场景()
            旧窗口.刷新渲染()
            Application.DoEvents()
            If 旧窗口.渲染页控件.低音开关.Enabled Then
                Console.WriteLine("FAIL 渲染页：没有渲染接口时不应允许调参")
                失败 += 1
            End If
            旧窗口.Close()
            Application.DoEvents()
            Thread.Sleep(50)
            Application.DoEvents()
        End Using

        If 失败 = 0 Then
            Console.WriteLine("PASS 声航界面构建、舞台绘制、IAMF 增益提交、渲染页能力门控")
            Return 0
        End If
        Console.WriteLine($"FAIL 声航界面 {失败} 项")
        Return 1
    End Function
End Module
