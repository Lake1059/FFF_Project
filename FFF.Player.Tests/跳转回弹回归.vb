Imports System
Imports System.Drawing
Imports System.Reflection
Imports System.Windows.Forms
Imports FFF.Player

''' <summary>
''' 进度条点击/拖动后“先跳回原播放位置、再跳到目标”回归：
''' 1. 普通轨道落点只发精确跳转（请求跳转到位置），关键帧跳转仅保留给章节标记；
''' 2. 异步 seek 尚未被快照采纳期间，100ms 刷新不得把滑条拉回旧播放位置；
''' 3. 快照收敛到容差内、清除媒体或超过挂起截止时间后，恢复跟随快照。
''' 跑法：FFF.Player.Tests.exe --seek-bounce-regression
''' </summary>
Friend Module 跳转回弹回归

    Private 失败数 As Integer
    Private 用例数 As Integer

    Private NotInheritable Class 测试夹具
        Implements IDisposable

        Public ReadOnly 窗体 As Form
        Public ReadOnly 进度条 As LakeUI.ExcellentTrackBar
        Public ReadOnly 呈现器 As 播放器界面呈现器
        Public 快照位置毫秒 As Double = 12000.0
        Public 精确跳转次数 As Integer
        Public 关键帧跳转次数 As Integer
        Public 最后精确目标毫秒 As Double = -1
        Public 最后关键帧目标毫秒 As Double = -1

        Public Sub New()
            窗体 = New Form With {
                .StartPosition = FormStartPosition.Manual,
                .Location = New Point(-3200, -3200),
                .Size = New Size(1000, 240),
                .ShowInTaskbar = False
            }
            进度条 = New LakeUI.ExcellentTrackBar With {
                .Location = New Point(20, 20),
                .Size = New Size(800, 32),
                .Minimum = 0,
                .Maximum = 120000
            }
            窗体.Controls.Add(进度条)
            Dim 音量条 As New LakeUI.ExcellentTrackBar()
            Dim 播放暂停按钮 As New LakeUI.ModernButton()
            Dim 解码按钮 As New LakeUI.ModernButton()
            Dim hdr按钮 As New LakeUI.ModernButton()
            Dim gainMap按钮 As New LakeUI.ModernButton()
            Dim 视频编码按钮 As New LakeUI.ModernButton()
            Dim 音频编码按钮 As New LakeUI.ModernButton()
            Dim 声道数按钮 As New LakeUI.ModernButton()
            Dim 双耳按钮 As New LakeUI.ModernButton()
            Dim 时间标签 As New LakeUI.HtmlColorLabel()
            Dim 状态栏 As New LakeUI.ModernPanel()
            Dim 画面控件 As New 播放器画面控件()
            Dim 图标 As New Bitmap(16, 16)

            呈现器 = New 播放器界面呈现器(
                进度条, 音量条, 播放暂停按钮, 图标, 图标,
                解码按钮, hdr按钮, gainMap按钮, 视频编码按钮, 音频编码按钮, 声道数按钮, 双耳按钮,
                时间标签, 状态栏,
                New Control(), New Control(), New Control(), New Control(), New Control(), New Control(),
                画面控件,
                Function() 构造快照(快照位置毫秒),
                Function() Nothing,
                Function() False,
                Function() 解码模式.GPU,
                Function() False)

            AddHandler 呈现器.请求跳转到位置,
                Sub(sender As Object, e As 播放器跳转请求事件参数)
                    精确跳转次数 += 1
                    最后精确目标毫秒 = e.位置.TotalMilliseconds
                End Sub
            AddHandler 呈现器.请求跳转到关键帧,
                Sub(sender As Object, e As 播放器跳转请求事件参数)
                    关键帧跳转次数 += 1
                    最后关键帧目标毫秒 = e.位置.TotalMilliseconds
                End Sub

            窗体.Show()
            进度条.CreateControl()
            呈现器.刷新()
        End Sub

        Public Sub 点击轨道(x As Integer, y As Integer)
            Dim 按下 As New MouseEventArgs(MouseButtons.Left, 1, x, y, 0)
            Dim 抬起 As New MouseEventArgs(MouseButtons.Left, 1, x, y, 0)
            Dim 按下方法 = GetType(LakeUI.ExcellentTrackBar).GetMethod("OnMouseDown", BindingFlags.Instance Or BindingFlags.NonPublic)
            Dim 抬起方法 = GetType(LakeUI.ExcellentTrackBar).GetMethod("OnMouseUp", BindingFlags.Instance Or BindingFlags.NonPublic)
            按下方法.Invoke(进度条, New Object() {按下})
            抬起方法.Invoke(进度条, New Object() {抬起})
        End Sub

        Public Sub 刷新()
            呈现器.刷新()
        End Sub

        Public Sub Dispose() Implements IDisposable.Dispose
            Try
                DirectCast(呈现器, IDisposable).Dispose()
            Catch
            End Try
            Try
                窗体.Close()
                窗体.Dispose()
            Catch
            End Try
        End Sub
    End Class

    Friend Function 运行() As Integer
        失败数 = 0
        用例数 = 0
        Try
            测普通点击发精确跳转且快照未收敛不回弹()
            测连续点击覆盖挂起目标()
            测章节标记走关键帧跳转且不回弹()
            测落点确认后按实际快照收敛()
            测清除媒体解除挂起()
            测超时兜底恢复跟随快照()
        Catch ex As Exception
            失败数 += 1
            用例数 += 1
            Console.WriteLine("  [FAIL] 未捕获异常: " & ex.ToString())
        End Try
        Console.WriteLine($"跳转回弹回归：{用例数} 条，失败 {失败数} 条")
        Return If(失败数 = 0, 0, 1)
    End Function

    Private Function 构造快照(位置毫秒 As Double) As 播放器快照
        Dim 原生 As New 原生播放器快照 With {
            .状态 = CUInt(播放状态.正在播放),
            .位置100纳秒 = CLng(位置毫秒 * 10000.0),
            .时长100纳秒 = 1200000000L,
            .已知总时长 = 1UI
        }
        Return New 播放器快照(原生)
    End Function

    Private Sub 检查(名称 As String, 条件 As Boolean)
        用例数 += 1
        If 条件 Then
            Console.WriteLine("  [PASS] " & 名称)
        Else
            失败数 += 1
            Console.WriteLine("  [FAIL] " & 名称)
        End If
    End Sub

    Private Function 轨道X(进度条 As LakeUI.ExcellentTrackBar, 位置毫秒 As Double) As Integer
        Return CInt(Math.Round(进度条.Padding.Left +
            (位置毫秒 - 进度条.Minimum) / (进度条.Maximum - 进度条.Minimum) *
            (进度条.ClientSize.Width - 进度条.Padding.Horizontal)))
    End Function

    Private Sub 测普通点击发精确跳转且快照未收敛不回弹()
        Using f As New 测试夹具()
            ' 避开任何章节标记，在 65.5s 附近点击
            Dim x = 轨道X(f.进度条, 65500)
            f.点击轨道(x, 16)
            检查("普通点击只触发一次精确跳转，不触发关键帧跳转",
                f.精确跳转次数 = 1 AndAlso f.关键帧跳转次数 = 0)
            检查("精确跳转目标在点击位置附近（±600ms）",
                Math.Abs(f.最后精确目标毫秒 - 65500) < 600)
            Dim 目标 = f.最后精确目标毫秒
            检查("点击后滑条立即处于目标位置", Math.Abs(f.进度条.Value - 目标) < 1.0)

            ' 模拟快照仍停留在旧位置 12s：连续 15 次 100ms 刷新都不能把滑条拉回去
            Dim 全部保持 As Boolean = True
            For i = 1 To 15
                f.刷新()
                If Math.Abs(f.进度条.Value - 目标) > 1.0 Then 全部保持 = False
            Next
            检查("快照仍为旧播放位置时连续刷新不回弹", 全部保持)

            ' 快照收敛到目标容差内（差 200ms < 800ms 容差）后恢复跟随快照
            f.快照位置毫秒 = 目标 - 200
            f.刷新()
            检查("快照进入容差后恢复跟随快照",
                Math.Abs(f.进度条.Value - f.快照位置毫秒) < 1.0)
        End Using
    End Sub

    Private Sub 测连续点击覆盖挂起目标()
        Using f As New 测试夹具()
            f.点击轨道(轨道X(f.进度条, 30000), 16)
            Dim 第一目标 = f.最后精确目标毫秒
            f.点击轨道(轨道X(f.进度条, 88000), 16)
            Dim 第二目标 = f.最后精确目标毫秒
            检查("第二次点击发出新的精确跳转", f.精确跳转次数 = 2 AndAlso 第二目标 <> 第一目标)
            f.刷新()
            检查("连续点击后保持最新目标而非首个目标",
                Math.Abs(f.进度条.Value - 第二目标) < 1.0 AndAlso 第二目标 > 80000)
        End Using
    End Sub

    Private Sub 测章节标记走关键帧跳转且不回弹()
        Using f As New 测试夹具()
            f.进度条.AddChapterMarker(60000, "第1章", LakeUI.ExcellentTrackBar.LabelSideEnum.TopOrLeft)
            Dim scale As Single = CSng(f.进度条.DeviceDpi / 96.0)
            Dim x = 轨道X(f.进度条, 60000)
            Dim y = CInt(Math.Round(2.0F * scale + 4.0F * scale))
            Dim 按下方法 = GetType(LakeUI.ExcellentTrackBar).GetMethod("OnMouseDown", BindingFlags.Instance Or BindingFlags.NonPublic)
            ' 只发 MouseDown 命中标记分支；若未被标记分支拦截，抬起时会走普通精确跳转
            按下方法.Invoke(f.进度条, New Object() {New MouseEventArgs(MouseButtons.Left, 1, x, y, 0)})
            RaiseMouseUpForTest(f.进度条)
            检查("章节标记命中触发关键帧跳转（1次）且不触发精确跳转",
                f.关键帧跳转次数 = 1 AndAlso f.精确跳转次数 = 0)
            检查("章节标记落点在 60s 附近", Math.Abs(f.最后关键帧目标毫秒 - 60000) < 5.0)
            f.刷新()
            检查("章节跳转快照未收敛时滑条保持在 60s 附近",
                Math.Abs(f.进度条.Value - 60000) < 5.0)
        End Using
    End Sub

    Private Sub 测落点确认后按实际快照收敛()
        Using f As New 测试夹具()
            f.点击轨道(轨道X(f.进度条, 65500), 16)
            f.刷新()
            检查("确认前仍保持点击目标", f.进度条.Value > 65000)
            ' 模拟原生返回 landing:keyframe：实际关键帧在 64s，落点已写进快照。
            f.快照位置毫秒 = 64000
            f.呈现器.确认跳转落点(64000)
            f.刷新()
            检查("确认落点后按实际快照收敛", Math.Abs(f.进度条.Value - 64000) < 1.0)
        End Using
    End Sub

    Private Sub 测清除媒体解除挂起()
        Using f As New 测试夹具()
            f.点击轨道(轨道X(f.进度条, 90000), 16)
            f.呈现器.清除媒体()
            f.快照位置毫秒 = 20000
            f.刷新()
            检查("清除媒体后不被旧挂起目标钉住", Math.Abs(f.进度条.Value - 20000) < 1.0)
        End Using
    End Sub

    Private Sub 测超时兜底恢复跟随快照()
        Using f As New 测试夹具()
            f.点击轨道(轨道X(f.进度条, 95000), 16)
            f.刷新()
            检查("超时前仍保持目标", f.进度条.Value > 90000)
            Dim 截止字段 = GetType(播放器界面呈现器).GetField("等待同步跳转截止Utc", BindingFlags.Instance Or BindingFlags.NonPublic)
            截止字段.SetValue(f.呈现器, DateTime.UtcNow.AddSeconds(-1))
            f.刷新()
            检查("超过截止时间后释放挂起并恢复旧快照同步", Math.Abs(f.进度条.Value - 12000) < 1.0)
        End Using
    End Sub

    Private Sub RaiseMouseUpForTest(进度条 As LakeUI.ExcellentTrackBar)
        Dim 抬起方法 = GetType(LakeUI.ExcellentTrackBar).GetMethod("OnMouseUp", BindingFlags.Instance Or BindingFlags.NonPublic)
        抬起方法.Invoke(进度条, New Object() {New MouseEventArgs(MouseButtons.Left, 1, 0, 0, 0)})
    End Sub

End Module
