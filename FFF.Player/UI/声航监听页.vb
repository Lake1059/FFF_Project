Option Strict On
Imports System.Numerics
Imports LakeUI

' 切页只暂停绘制。分析订阅由持有播放器的声航窗口在开窗/关窗时成对管理。
Friend NotInheritable Class 声航监听页
    Inherits UserControl

    Private ReadOnly 获取播放器 As Func(Of IntPtr)
    Private ReadOnly 刷新钟 As New Global.System.Windows.Forms.Timer With {.Interval = 100}
    Private ReadOnly 区间读取 As New 声航区间读取器()
    Private ReadOnly 内容 As New FlowLayoutPanel With {.Dock = DockStyle.Fill, .FlowDirection = FlowDirection.TopDown,
        .WrapContents = False, .AutoScroll = True, .Padding = New Padding(16, 10, 16, 16), .BackColor = Color.FromArgb(24, 24, 24)}
    Private ReadOnly 正文字体 As New Font("Microsoft YaHei UI", 9.0F)
    Private ReadOnly 标题字体 As New Font("Microsoft YaHei UI", 10.5F, FontStyle.Bold)
    Private Shared ReadOnly 强调 As Color = 声航界面主题.强调
    Private Shared ReadOnly 常色 As Color = 声航界面主题.表面
    Private Shared ReadOnly 选中色 As Color = 声航界面主题.强调底
    Private Shared ReadOnly 警色 As Color = 声航界面主题.危险
    Private ReadOnly 路由, 回执, 旁路回执, 目标提示, 节目, 响度, 输出, 反馈 As HtmlColorLabel
    Private ReadOnly 模式(6), 目标(2), 档位(3) As ModernButton
    Private ReadOnly 衰减, 切断, 清除, 归零, 旁路 As ModernButton
    Private 按住 As 声航按住独听
    Private 按住按钮 As ModernButton
    Private 按住键 As Keys
    Private 按住来自鼠标 As Boolean
    Private ReadOnly 声道组 As New List(Of 声道行)
    Private Shared ReadOnly 档值 As Single() = {-10, -15, -20, -30}
    Private Shared ReadOnly 扬声器名 As String() = {"FL", "FR", "FC", "LFE", "BL", "BR", "FLC", "FRC", "BC", "SL", "SR", "TC", "TFL", "TFC", "TFR", "TBL", "TBC", "TBR"}
    Private 当前代 As UInteger
    Private 当前播放器 As IntPtr
    Private 反馈截止 As Long
    Private 当前旁路 As Boolean

    Friend Event 操作反馈(消息 As String)

    Private Class 声道行
        Friend 容器 As FlowLayoutPanel
        Friend 声道, 数值 As HtmlColorLabel
        Friend 电平 As ExcellentProgressBar
        Friend 独听, 静音, 按住 As ModernButton
    End Class

    Friend Sub New(取句柄 As Func(Of IntPtr))
        ArgumentNullException.ThrowIfNull(取句柄)
        获取播放器 = 取句柄
        BackColor = Color.FromArgb(24, 24, 24)
        AutoScaleMode = AutoScaleMode.Dpi
        AutoScaleDimensions = New SizeF(96, 96)
        Font = 正文字体
        内容.SuspendLayout()
        Controls.Add(内容)
        路由 = 标签(内容, "输出监听", 630, True)
        回执 = 标签(内容, "", 630)
        Dim 操作行 = 新行()
        切断 = 按钮(操作行, "CUT", 88, Sub() 处理(声航监听.切换CUT(取当前())))
        衰减 = 按钮(操作行, "DIM", 88, Sub() 处理(声航监听.切换DIM(取当前())))
        For i = 0 To 档位.Length - 1
            Dim 值 = 档值(i)
            档位(i) = 按钮(操作行, $"{值} dB", 62, Sub() 调档(值))
        Next
        清除 = 按钮(操作行, "清试听 · 保留 CUT", 145, Sub() 处理(声航监听.清除试听(取当前())))
        Dim 旁路行 = 新行()
        旁路 = 按钮(旁路行, "旁路监听处理", 152, Sub() 处理(声航监听.切换旁路(取当前())))
        标签(旁路行, "旁路监听选听与设备处理；保留主音量、主静音、CUT和输出保护。", 482)
        旁路回执 = 标签(内容, "", 630)
        Dim 模式行 = 新行()
        For i = 0 To 模式.Length - 1
            Dim 编号 = CUInt(i)
            模式(i) = 按钮(模式行, 声航监听.模式名(编号), 80, Sub() 处理(声航监听.选择模式(取当前(), 当前代, 编号)))
        Next
        目标提示 = 标签(内容, "", 630)
        Dim 目标行 = 新行()
        目标(0) = 按钮(目标行, "自动", 88, Sub() 指定目标(0UI))
        目标(2) = 按钮(目标行, "耳机", 88, Sub() 指定目标(2UI))
        目标(1) = 按钮(目标行, "确认已连接实体音箱", 174, Sub() 指定目标(1UI))
        标签(目标行, "确认不会自动发声", 206)
        反馈 = 标签(内容, "", 630)
        Dim 测量行 = 新行()
        节目 = 标签(测量行, "节目参考", 420, True)
        归零 = 按钮(测量行, "重置节目与输出测量", 168, Sub() 处理(声航监听.重置测量(取当前())))
        响度 = 标签(内容, "", 630)
        输出 = 标签(内容, "", 630, True)
        标签(内容, "PCM 槽位             峰值条（−60 至 0 dBFS）           峰值   /   RMS   /   保持  ·  dBFS", 630)
        内容.ResumeLayout()
        AddHandler 刷新钟.Tick, Sub() 同步()
        AddHandler Me.VisibleChanged, Sub() 同步可见性()
        AddHandler Me.HandleCreated, Sub() 同步可见性()
        AddHandler Me.HandleDestroyed, Sub()
                                           刷新钟.Stop()
                                           区间读取.清除()
                                           结束临时独听()
                                       End Sub
    End Sub

    ' 部分页签容器不转发祖先窗体的 VisibleChanged，由窗口显式通知开关。
    Friend Sub 同步可见性(Optional 窗口可见 As Boolean = True)
        If IsDisposed OrElse Disposing Then Return
        Dim 首次启用 = Not 刷新钟.Enabled
        刷新钟.Enabled = 窗口可见 AndAlso IsHandleCreated AndAlso Visible
        If 刷新钟.Enabled Then
            If 首次启用 Then 同步()
        Else
            区间读取.清除()
            结束临时独听()
        End If
    End Sub

    Private Function 新行() As FlowLayoutPanel
        Dim 行 As New FlowLayoutPanel With {.AutoSize = True, .AutoSizeMode = AutoSizeMode.GrowAndShrink,
            .WrapContents = False, .Margin = New Padding(0, 3, 0, 3), .Padding = New Padding(8, 2, 8, 2),
            .BackColor = Color.FromArgb(32, 32, 32)}
        内容.Controls.Add(行)
        Return 行
    End Function

    Private Function 标签(容器 As Control, 文本 As String, 宽 As Integer, Optional 标题 As Boolean = False) As HtmlColorLabel
        Dim 项 As New HtmlColorLabel With {.AutoSize = False, .Size = New Size(宽, 32), .Margin = New Padding(4, 1, 2, 1),
            .BackColor = Color.Transparent, .ForeColor = If(标题, 强调, Color.FromArgb(220, 220, 220)),
            .TextAlign = HtmlColorLabel.TextAlignEnum.MiddleLeft, .Font = If(标题, 标题字体, 正文字体), .Text = 文本}
        容器.Controls.Add(项)
        Return 项
    End Function

    Private Function 按钮(容器 As Control, 文本 As String, 宽 As Integer, 执行 As Action) As ModernButton
        Dim 项 As New ModernButton With {.AutoSize = False, .Size = New Size(宽, 32), .BackColor = Color.Transparent,
            .BackColor1 = 常色, .BorderColor = Color.FromArgb(52, 52, 52), .BorderSize = 0, .BorderRadius = 5,
            .HoverBackColor1 = Color.FromArgb(40, 220, 220, 220), .PressedBackColor1 = Color.FromArgb(80, 220, 220, 220),
            .ForeColor = Color.FromArgb(220, 220, 220), .Font = 正文字体, .Text = 文本, .Enabled = False}
        AddHandler 项.Click, Sub() 执行()
        容器.Controls.Add(项)
        Return 项
    End Function

    Private Shared Sub 标记(项 As ModernButton, 可用 As Boolean, 选中 As Boolean, Optional 警告 As Boolean = False)
        项.Enabled = 可用
        项.BackColor1 = If(选中, If(警告, 警色, 选中色), 常色)
    End Sub

    Private Function 取当前() As IntPtr
        Dim p = 获取播放器()
        Return If(p = 当前播放器, p, IntPtr.Zero)
    End Function

    Private Sub 指定目标(编号 As UInteger)
        Dim 已存 As Boolean
        Dim 成功 = 声航监听.设定目标(取当前(), 当前代, 编号, 已存)
        处理(成功, 已存)
    End Sub

    Private Sub 调档(值 As Single)
        Dim 已存 As Boolean
        Dim 成功 = 声航监听.设定DIM(取当前(), 当前代, 值, 已存)
        处理(成功, 已存)
    End Sub

    Private Sub 开始临时独听(项 As ModernButton, 槽 As Integer, 鼠标 As Boolean, Optional 键 As Keys = Keys.None)
        If 按住 IsNot Nothing Then Return
        Dim 令牌 = 声航监听.开始按住独听(取当前(), 当前代, 槽)
        If 令牌 Is Nothing Then
            处理(False)
            Return
        End If
        按住 = 令牌
        按住按钮 = 项
        按住来自鼠标 = 鼠标
        按住键 = 键
        If 鼠标 Then 项.Capture = True
        同步()
    End Sub

    Friend Sub 结束临时独听()
        If 按住 Is Nothing Then Return
        Dim 令牌 = 按住
        Dim 项 = 按住按钮
        按住 = Nothing
        按住按钮 = Nothing
        按住键 = Keys.None
        按住来自鼠标 = False
        Dim player = 获取播放器()
        Dim 成功 = 声航监听.结束按住独听(player, 令牌)
        If 项 IsNot Nothing AndAlso Not 项.IsDisposed Then 项.Capture = False
        If Not 成功 Then
            ' 保留令牌以便后续失焦、关窗再试；失败不能显示成已撤销。
            按住 = 令牌
            反馈截止 = Environment.TickCount64 + 6000
            反馈.ForeColor = Color.SandyBrown
            反馈.Text = "按住独听尚未撤销，请使用清试听或重试。"
            RaiseEvent 操作反馈(反馈.Text)
        End If
    End Sub

    Private Sub 清理按住输入()
        声航监听.放弃按住独听(按住)
        Dim 项 = 按住按钮
        按住 = Nothing
        按住按钮 = Nothing
        按住键 = Keys.None
        按住来自鼠标 = False
        If 项 IsNot Nothing AndAlso Not 项.IsDisposed Then 项.Capture = False
    End Sub

    Friend Sub 会话已更换()
        区间读取.清除()
        清理按住输入()
        当前播放器 = IntPtr.Zero
        当前代 = 0UI
    End Sub

    Private Sub 配置按住(项 As ModernButton, 槽 As Integer)
        项.ToolTipText = "按住鼠标左键，或聚焦后按住空格 / Enter；松开恢复原独听，Mute 始终优先。"
        AddHandler 项.MouseDown, Sub(sender, e)
                                    If e.Button = MouseButtons.Left Then 开始临时独听(项, 槽, True)
                                End Sub
        AddHandler 项.MouseUp, Sub(sender, e)
                                  If e.Button = MouseButtons.Left AndAlso 按住来自鼠标 Then 结束临时独听()
                              End Sub
        AddHandler 项.MouseCaptureChanged, Sub()
                                              If 按住按钮 Is 项 AndAlso 按住来自鼠标 AndAlso Not 项.Capture Then 结束临时独听()
                                          End Sub
        AddHandler 项.PreviewKeyDown, Sub(sender, e)
                                         If e.KeyCode = Keys.Space OrElse e.KeyCode = Keys.Enter Then e.IsInputKey = True
                                     End Sub
        AddHandler 项.KeyDown, Sub(sender, e)
                                  If e.KeyCode <> Keys.Space AndAlso e.KeyCode <> Keys.Enter Then Return
                                  e.Handled = True
                                  e.SuppressKeyPress = True
                                  开始临时独听(项, 槽, False, e.KeyCode)
                              End Sub
        AddHandler 项.KeyUp, Sub(sender, e)
                                If e.KeyCode <> Keys.Space AndAlso e.KeyCode <> Keys.Enter Then Return
                                e.Handled = True
                                e.SuppressKeyPress = True
                                If 按住按钮 Is 项 AndAlso Not 按住来自鼠标 AndAlso 按住键 = e.KeyCode Then 结束临时独听()
                            End Sub
        AddHandler 项.LostFocus, Sub()
                                    If 按住按钮 Is 项 Then 结束临时独听()
                                End Sub
        AddHandler 项.EnabledChanged, Sub()
                                         If Not 项.Enabled AndAlso 按住按钮 Is 项 Then 结束临时独听()
                                     End Sub
    End Sub

    Private Sub 处理(成功 As Boolean, Optional 已存 As Boolean = True)
        反馈截止 = Environment.TickCount64 + 3000
        反馈.ForeColor = If(成功 AndAlso 已存, 强调, Color.SandyBrown)
        反馈.Text = If(Not 成功, "操作未接受，请检查设备或播放状态。", If(已存, "操作已接受。", "已应用，设备偏好未写入磁盘。"))
        同步()
    End Sub

    Private Sub 同步()
        Dim s As New 声航监听快照
        当前播放器 = 获取播放器()
        Dim 读到 = 声航监听.读取(当前播放器, s)
        当前代 = s.generation
        If 按住 IsNot Nothing AndAlso (当前播放器 <> 按住.播放器 OrElse
            (读到 AndAlso Not 声航监听.校验按住独听(当前播放器, s, 按住))) Then 清理按住输入()
        Dim 可用 = 读到 AndAlso s.可监听
        If Not 可用 Then 区间读取.清除()
        Dim b As New 声航监听旁路状态
        Dim 有旁路 = 可用 AndAlso 声航监听.读取旁路(当前播放器, b) AndAlso b.generation = s.generation
        当前旁路 = 有旁路 AndAlso b.bypassed <> 0UI
        路由.Text = If(可用, $"输出监听   /   PCM   {s.channels} ch   ·   {s.sampleRate} Hz   ·   {If(s.running <> 0UI, "运行中", "等待输出")}",
                    If(读到, s.摘要, "监听不可用 · 等待播放器或原生接口"))
        回执.Text = If(可用, $"{If(当前旁路, "保留设置：", "")}{s.摘要}     请求 {s.requestId}   /   输出回执 {s.appliedRequest}", "当前无可控制的 PCM 输出。")
        标记(旁路, 有旁路, 当前旁路)
        旁路.Text = If(当前旁路, "恢复监听处理", "旁路监听处理")
        If 有旁路 Then
            Dim 已提交 = b.appliedRequest <> 0UI AndAlso b.appliedRequest = b.requestId
            Dim 实际 = If(b.appliedRequest = 0UI, "本段尚无提交", If(b.effectiveBypassed <> 0UI, "上次输出：已旁路", "上次输出：监听处理"))
            旁路回执.Text = $"{If(当前旁路, "请求：旁路监听处理", "请求：恢复监听处理")} · {If(已提交, "当前请求已提交", "等待输出提交")} · {实际}"
        Else
            旁路回执.Text = If(可用, "当前内核未提供监听旁路。", "旁路监听处理   /   —")
        End If
        标记(切断, 可用, s.cut <> 0UI, True)
        切断.Text = If(s.cut <> 0UI, "解除 CUT", "CUT")
        标记(衰减, 可用, s.dimDb < 0)
        清除.Enabled = 可用
        归零.Enabled = 可用
        Dim 档 = If(可用, 声航监听.DIM档位(s), 0.0F)
        For i = 0 To 档位.Length - 1
            标记(档位(i), 可用, 档值(i) = 档)
        Next
        For i = 0 To 模式.Length - 1
            标记(模式(i), 可用 AndAlso (i = 0 OrElse i = 6 OrElse s.channels = 2UI), 可用 AndAlso s.mode = CUInt(i))
        Next
        For i = 0 To 目标.Length - 1
            标记(目标(i), 可用 AndAlso (i <> 2 OrElse s.channels = 2UI), 可用 AndAlso s.target = CUInt(i))
        Next
        Dim 设备 = If(s.target = 1UI, "实体音箱", If(s.target = 2UI, "耳机", "自动"))
        Dim 许可 = If(s.testing <> 0UI, "测试中", If(s.testAllowed <> 0UI AndAlso s.target = 1UI, "可在渲染页测试", "测试锁定 · 核对接线后确认实体音箱"))
        目标提示.Text = If(可用, $"物理目标   /   {设备}   ·   {许可}", "物理目标   /   —")
        If Environment.TickCount64 >= 反馈截止 Then
            反馈.ForeColor = Color.FromArgb(163, 180, 200)
            反馈.Text = "DIM 档位仅调整衰减量。左、右、中、侧及互换仅限双声道。"
        End If
        Dim 有节目 = 可用 AndAlso s.programmeChannels > 0UI AndAlso s.programmeRate > 0UI
        节目.Text = If(有节目, $"节目参考   /   {s.programmeChannels} ch   ·   {s.programmeRate} Hz", "节目参考   /   暂无样本")
        响度.Text = If(有节目, $"M {读数(s.momentary)}    S {读数(s.shortTerm)}    I {读数(s.integrated)} LUFS     LRA {读数(s.rangeLu)} LU     TP {读数(s.maxTruePeak)} dBTP", "M —     S —     I — LUFS     LRA — LU     TP — dBTP")
        Dim 区间 As New 声航监听快照
        Dim 标志 As 声航区间标志 = 声航区间标志.无新增
        Dim 已读区间 = 可用 AndAlso Visible AndAlso IsHandleCreated AndAlso 区间读取.读取(当前播放器, 当前代, 区间, 标志)
        Dim 有峰 = 已读区间 AndAlso 声航监听.有区间峰(区间, 标志)
        Dim 有表 = 已读区间 AndAlso 区间.subscribed <> 0UI AndAlso 区间读取.本段有样本
        Dim 说明 = If(已读区间, 声航监听.区间说明(标志),
            If(声航监听.支持区间, "区间读取暂不可用", "当前内核未提供区间峰值"))
        输出.Text = If(已读区间,
            $"物理输出   /   削波 {区间.clips}   ·   提交块 {区间.sequence}{If(说明 = "", "", "   ·   " & 说明)}",
            "物理输出   /   " & If(可用, 说明, "等待测量"))
        输出.ForeColor = If((已读区间 AndAlso 区间.clips > 0UI) OrElse (标志 And 声航区间标志.缺口) <> 0,
            Color.SandyBrown, 强调)
        同步声道(s, 区间, If(可用, CInt(s.channels), 0), 有峰, 有表)
    End Sub

    Private Shared Function 读数(值 As Single) As String
        Return If(Single.IsFinite(值) AndAlso 值 > -120, 值.ToString("0.0"), "—")
    End Function

    Private Shared Function 分贝(值 As Single) As Single
        Return If(Single.IsFinite(值) AndAlso 值 > 0, 20.0F * MathF.Log10(值), -120.0F)
    End Function

    Private Function 建声道(槽 As Integer) As 声道行
        Dim 行 As New 声道行 With {.容器 = 新行()}
        行.容器.SuspendLayout()
        行.声道 = 标签(行.容器, "", 76)
        行.电平 = New ExcellentProgressBar With {.Minimum = 0, .Maximum = 600, .Value = 0, .Size = New Size(200, 18),
            .Margin = New Padding(4, 9, 4, 0), .BackColor = Color.Transparent, .BackColor1 = 常色,
            .TrackColor = 常色, .FillColor = 强调, .BorderRadius = 4, .AnimationDuration = 80, .Text = ""}
        行.容器.Controls.Add(行.电平)
        行.数值 = 标签(行.容器, "", 182)
        行.独听 = 按钮(行.容器, "锁定独听", 70, Sub() 处理(声航监听.切换声道(取当前(), 当前代, 槽, True)))
        行.静音 = 按钮(行.容器, "静音", 58, Sub() 处理(声航监听.切换声道(取当前(), 当前代, 槽, False)))
        行.按住 = 按钮(行.容器, "按住独听", 70, Sub() Return)
        配置按住(行.按住, 槽)
        ' LakeUI controls participate in the parent window's PerMonitorV2/DPI
        ' layout. Do not scale this row a second time; doing so doubled sizes on
        ' 125% and 150% displays and made the fixed-width meter row clip buttons.
        行.容器.ResumeLayout()
        Return 行
    End Function

    Private Sub 同步声道(s As 声航监听快照, 区间 As 声航监听快照, 数量 As Integer, 有峰 As Boolean, 有表 As Boolean)
        While 声道组.Count < 数量
            声道组.Add(建声道(声道组.Count))
        End While
        Dim 布局 = If(BitOperations.PopCount(s.channelMask) = 数量, s.channelMask, 0UI)
        For i = 0 To 声道组.Count - 1
            Dim 行 = 声道组(i)
            行.容器.Visible = i < 数量
            If i >= 数量 Then Continue For
            Dim 位置 = BitOperations.TrailingZeroCount(布局)
            If 布局 <> 0UI Then 布局 = 布局 And (布局 - 1UI)
            行.声道.Text = $"{i + 1:00}   {If(位置 < 扬声器名.Length, 扬声器名(位置), "CH")}"
            Dim 位 = 1UI << i
            标记(行.独听, True, (s.soloMask And 位) <> 0UI)
            标记(行.静音, True, (s.muteMask And 位) <> 0UI, True)
            标记(行.按住, Not 当前旁路, 按住 IsNot Nothing AndAlso 按住.活动 AndAlso 按住.按住掩码 = 位)
            Dim 峰 = If(有峰 AndAlso 区间.peak IsNot Nothing AndAlso i < 区间.peak.Length,
                分贝(区间.peak(i)), -120.0F)
            行.电平.Value = CInt(Math.Clamp(峰 + 60.0F, 0.0F, 60.0F) * 10)
            行.电平.FillColor = If(峰 >= 0, Color.Salmon, If(峰 >= -6, Color.SandyBrown, 强调))
            Dim 均方 = If(有表 AndAlso 区间.rms IsNot Nothing AndAlso i < 区间.rms.Length, 分贝(区间.rms(i)), -120.0F)
            Dim 保持 = If(有表 AndAlso 区间.hold IsNot Nothing AndAlso i < 区间.hold.Length, 分贝(区间.hold(i)), -120.0F)
            行.数值.Text = $"{If(有峰, 读数(峰), "—")}   /   {If(有表, 读数(均方), "—")}   /   {If(有表, 读数(保持), "—")}"
        Next
    End Sub

    Protected Overrides Sub Dispose(disposing As Boolean)
        If disposing Then
            结束临时独听()
            刷新钟.Dispose()
            正文字体.Dispose()
            标题字体.Dispose()
        End If
        MyBase.Dispose(disposing)
    End Sub
End Class
