Option Strict On
Imports System.IO
Imports System.Text.Json
Imports LakeUI

' 仪表刷新只写状态标签，绝不回填正在编辑的草稿；所有配置均由用户显式提交。
Friend NotInheritable Class 声航设备处理
    Inherits ModernPanel

    Friend Event 操作反馈(消息 As String)

    Private ReadOnly 取句柄 As Func(Of IntPtr)
    Private ReadOnly 内容 As New FlowLayoutPanel With {.Dock = DockStyle.Fill, .FlowDirection = Global.System.Windows.Forms.FlowDirection.TopDown,
        .WrapContents = False, .AutoScroll = True, .Padding = New Padding(14, 10, 14, 16)}
    Private ReadOnly 正文字体 As New Font("Microsoft YaHei UI", 9.0F)
    Private ReadOnly 标题字体 As New Font("Microsoft YaHei UI", 10.5F, FontStyle.Bold)
    Private Shared ReadOnly 背景色 As Color = 声航界面主题.背景
    Private Shared ReadOnly 表面色 As Color = 声航界面主题.表面
    Private Shared ReadOnly 正文色 As Color = 声航界面主题.正文
    Private Shared ReadOnly 次字色 As Color = 声航界面主题.次要
    Private ReadOnly 路由, 处理状态, 匹配状态, 分支仪表, 延迟状态, 声学状态, 反馈, 草稿状态 As HtmlColorLabel
    Private ReadOnly 启用 As New ModernCheckBox()
    Private ReadOnly 淡化 As ModernNumericUpDown = 数字(0, 100, 10, 1)
    Private ReadOnly 窗长 As ModernNumericUpDown = 数字(0, 60000, 400, 0)
    Private ReadOnly 余量 As ModernNumericUpDown = 数字(0, 24, 1, 1)
    Private ReadOnly 分支选择 As New ModernComboBox()
    Private ReadOnly 矩阵开关 As New ModernCheckBox()
    Private ReadOnly 布局确认 As New ModernCheckBox()
    Private ReadOnly 分频 As ModernNumericUpDown = 数字(20, 300, 80, 1)
    Private ReadOnly 重定向 As ModernNumericUpDown = 数字(-60, 12, 0, 1)
    Private ReadOnly 原始LFE As ModernNumericUpDown = 数字(-60, 12, 0, 1)
    Private ReadOnly FIR开关 As New ModernCheckBox()
    Private ReadOnly FIR路径 As New ModernTextBox With {.Size = New Size(120, 32), .MultiLine = False}
    Private ReadOnly FIR延迟 As ModernNumericUpDown = 数字(0, 10000000, 0, 0)
    Private ReadOnly 通道区 As New FlowLayoutPanel With {.FlowDirection = Global.System.Windows.Forms.FlowDirection.TopDown, .WrapContents = False, .AutoSize = True}
    Private ReadOnly 通道行 As New List(Of 物理行)()
    Private ReadOnly SOFA开关 As New ModernCheckBox()
    Private ReadOnly SOFA路径 As New ModernTextBox With {.Size = New Size(120, 32), .MultiLine = False}
    Private ReadOnly 偏航 As ModernNumericUpDown = 数字(-180, 180, 0, 1)
    Private ReadOnly 俯仰 As ModernNumericUpDown = 数字(-180, 180, 0, 1)
    Private ReadOnly 横滚 As ModernNumericUpDown = 数字(-180, 180, 0, 1)
    Private ReadOnly 应用处理, 应用声学, A路, B路, 开始匹配, 锁定匹配, 清除匹配, 保存Profile, 导入Profile As ModernButton
    Private 当前播放器 As IntPtr
    Private 当前代 As UInteger
    Private 当前签名 As String = ""
    Private 当前监听 As 声航监听快照
    Private 当前处理 As 声航设备快照
    Private 草稿 As New 声航处理草稿()
    Private 声学草稿 As New 声航声学草稿()
    Private 当前分支 As Integer
    Private 处理已读取, 声学已读取, 正在装载, 处理已改, 声学已改 As Boolean
    Private 处理配置号, 声学配置号, 等待处理号, 等待声学号, 等待命令号 As UInteger
    Private Shared ReadOnly 扬声器名 As String() = {"FL", "FR", "FC", "LFE", "BL", "BR", "FLC", "FRC", "BC", "SL", "SR", "TC", "TFL", "TFC", "TFR", "TBL", "TBC", "TBR"}

    Private NotInheritable Class 物理行
        Friend Trim, Delay As ModernNumericUpDown
        Friend Polarity, Small, Subwoofer, MuteSub, OriginalLfe As ModernCheckBox
    End Class

    Friend Sub New(获取播放器 As Func(Of IntPtr))
        ArgumentNullException.ThrowIfNull(获取播放器)
        取句柄 = 获取播放器
        BackColor = 背景色
        BackColor1 = BackColor
        BorderSize = 0
        Font = 正文字体
        ForeColor = 正文色
        内容.BackColor = 背景色
        Controls.Add(内容)
        内容.SuspendLayout()
        路由 = 标签(内容, "设备处理 · 等待当前 PCM 端点", True)
        标签(内容, "A/B 共享同一源、端点与格式；参数先编辑，再一次提交。比较前请关闭播放器的动态响度归一化。")
        处理状态 = 标签(内容, "尚未读取处理状态。")
        匹配状态 = 标签(内容, "同段 RMS 匹配：尚未开始。")
        分支仪表 = 标签(内容, 声航设备.分支读数(Nothing))
        分支仪表.Height = 96
        延迟状态 = 标签(内容, "延迟：—")
        Dim 操作 = 新行()
        A路 = 按钮(操作, "监听 A", 88, Sub() 发送命令(1UI, 0UI))
        B路 = 按钮(操作, "监听 B", 88, Sub() 发送命令(1UI, 1UI))
        开始匹配 = 按钮(操作, "开始同段 RMS", 125, Sub() 发送命令(2UI, 0UI))
        锁定匹配 = 按钮(操作, "锁定匹配", 100, Sub() 发送命令(3UI, 0UI))
        清除匹配 = 按钮(操作, "清除匹配", 100, Sub() 发送命令(4UI, 0UI))
        标签(内容, "匹配先衰减较响分支，余量不足、削波、限幅或外部增益变化会失效；动态响度归一化开启时不能锁定同段匹配。")
        Dim 总行 = 新行()
        配置开关(启用, "启用设备处理", 总行)
        行标签(总行, "淡化 ms") : 总行.Controls.Add(淡化)
        行标签(总行, "最短 RMS ms") : 总行.Controls.Add(窗长)
        行标签(总行, "余量 dB") : 总行.Controls.Add(余量)
        应用处理 = 按钮(总行, "应用两分支", 114, AddressOf 提交处理, True)
        Dim 分支行 = 新行()
        行标签(分支行, "编辑分支")
        配置组合(分支选择, {"A", "B"}, 70, 分支行)
        配置开关(矩阵开关, "启用矩阵", 分支行)
        按钮(分支行, "单位矩阵", 96, Sub() 设置矩阵(0))
        按钮(分支行, "立体声互换", 108, Sub() 设置矩阵(1))
        按钮(分支行, "立体声 Mono", 115, Sub() 设置矩阵(2))
        按钮(分支行, "复制到另一分支", 138, AddressOf 复制分支)
        Dim 矩阵行 = 新行()
        按钮(矩阵行, "导入矩阵 JSON", 132, AddressOf 读矩阵)
        按钮(矩阵行, "导出矩阵 JSON", 132, AddressOf 写矩阵)
        标签(内容, "矩阵 JSON：576 个系数，顺序为 输出槽位×24 + 输入槽位；LFE 输入独立标记，单位/互换/Mono 预设均显示在草稿中。")
        Dim 低频行 = 新行()
        配置开关(布局确认, "已核对当前物理映射", 低频行)
        行标签(低频行, "分频 Hz") : 低频行.Controls.Add(分频)
        行标签(低频行, "重定向 dB") : 低频行.Controls.Add(重定向)
        行标签(低频行, "原始 LFE dB") : 低频行.Controls.Add(原始LFE)
        标签(内容, "小箱必须有已安装的低音炮；低音炮临时静音仍保留系统路由。耳机路径须清除音箱低频掩码。")
        Dim FIR行 = 新行()
        配置开关(FIR开关, "校正 FIR", FIR行)
        装饰文本框(FIR路径) : FIR行.Controls.Add(FIR路径)
        按钮(FIR行, "选择 WAV", 95, AddressOf 选择FIR)
        Dim FIR声明 = 新行()
        行标签(FIR声明, "IR 内已有的参考延迟（帧）") : FIR声明.Controls.Add(FIR延迟)
        标签(内容, "导入已设计的校正 WAV；原样保留主峰。声明延迟用于 A/B 对齐，不能再叠加为扬声器相对延迟。")
        标签(内容, "物理槽位       Trim dB       Delay ms       极性反转    小箱    已装 Sub    Sub 静音    原始 LFE 输入", True)
        内容.Controls.Add(通道区)
        草稿状态 = 标签(内容, "草稿尚未绑定端点。")
        Dim Profile行 = 新行()
        保存Profile = 按钮(Profile行, "保存 Profile", 128, AddressOf 写Profile)
        导入Profile = 按钮(Profile行, "导入 Profile 草稿", 145, AddressOf 读Profile)
        按钮(Profile行, "读取当前配置", 132, AddressOf 重新读取)
        标签(内容, "Profile 绑定设备标识、采样率、声道数和 mask；导入只生成草稿。设备不匹配时撤销物理校准并重新确认。")
        标签(内容, "空间声学 · 可选 SOFA 与手动姿态", True)
        Dim SOFA行 = 新行()
        配置开关(SOFA开关, "启用 SOFA", SOFA行)
        装饰文本框(SOFA路径) : SOFA行.Controls.Add(SOFA路径)
        按钮(SOFA行, "选择 SOFA", 102, AddressOf 选择SOFA)
        Dim 姿态 = 新行()
        行标签(姿态, "Yaw °") : 姿态.Controls.Add(偏航)
        行标签(姿态, "Pitch °") : 姿态.Controls.Add(俯仰)
        行标签(姿态, "Roll °") : 姿态.Controls.Add(横滚)
        按钮(姿态, "姿态归零", 95, Sub()
                                      偏航.Value = 0 : 俯仰.Value = 0 : 横滚.Value = 0
                                  End Sub)
        Dim 声学操作 = 新行()
        应用声学 = 按钮(声学操作, "应用声学设置", 126, AddressOf 提交声学, True)
        按钮(声学操作, "个人声学档案与盲测", 176, AddressOf 打开听者库)
        声学状态 = 标签(内容, "尚未读取声学状态。")
        标签(内容, "姿态正方向：Yaw 向右转头，Pitch 抬头，Roll 右耳向下（均为 ±180°）。<br>SOFA 未准备、资产失败或布局不支持时使用参数化回退；已双耳输入不重复处理。姿态只作用于监听，节目参考不旋转。")
        反馈 = 标签(内容, "等待当前播放会话。")
        For Each c As HtmlColorLabel In New HtmlColorLabel() {路由, 处理状态, 匹配状态, 分支仪表, 延迟状态, 声学状态, 反馈, 草稿状态}
            c.ForeColor = 正文色
        Next
        内容.ResumeLayout()
        AddHandler 内容.SizeChanged, AddressOf 调整布局
        调整布局(Nothing, EventArgs.Empty)
        AddHandler 分支选择.SelectedIndexChanged, AddressOf 切换编辑分支
        监听编辑(启用, False) : 监听编辑(淡化, False) : 监听编辑(窗长, False) : 监听编辑(余量, False)
        For Each c As Control In New Control() {矩阵开关, 布局确认, 分频, 重定向, 原始LFE, FIR开关, FIR路径, FIR延迟}
            监听编辑(c, False)
        Next
        For Each c As Control In New Control() {SOFA开关, SOFA路径, 偏航, 俯仰, 横滚}
            监听编辑(c, True)
        Next
        更新按钮(False, False)
    End Sub

    Private Function 新行() As FlowLayoutPanel
        Dim row As New FlowLayoutPanel With {.AutoSize = True, .AutoSizeMode = AutoSizeMode.GrowAndShrink,
            .WrapContents = True, .MaximumSize = New Size(760, 0), .BackColor = 表面色,
            .Padding = New Padding(6), .Margin = New Padding(0, 4, 0, 4)}
        内容.Controls.Add(row)
        Return row
    End Function

    Private Sub 调整布局(sender As Object, e As EventArgs)
        Dim 最小宽度 = LogicalToDeviceUnits(120)
        Dim available = Math.Max(最小宽度, 内容.ClientSize.Width - 内容.Padding.Horizontal - SystemInformation.VerticalScrollBarWidth)
        For Each item As Control In 内容.Controls
            If TypeOf item Is HtmlColorLabel Then
                item.Width = available
            ElseIf TypeOf item Is FlowLayoutPanel AndAlso item IsNot 通道区 Then
                item.MaximumSize = New Size(available, 0)
            End If
        Next
        Dim 预留宽度 = LogicalToDeviceUnits(230)
        ' 内容/FlowLayoutPanel 是原生控件，ClientSize 为设备像素；ModernTextBox.Width 是逻辑单位。
        ' 先按设备像素分配，再转换回逻辑宽度，避免高 DPI 下重复缩放或把输入框压缩到最小值。
        Dim 路径物理宽度 = Math.Max(最小宽度, available - 预留宽度)
        Dim 路径逻辑宽度 = Math.Max(120, CInt(Math.Floor(路径物理宽度 * 96.0F / Math.Max(96, DeviceDpi))))
        FIR路径.Width = 路径逻辑宽度
        SOFA路径.Width = 路径逻辑宽度
    End Sub

    Private Function 标签(parent As Control, text As String, Optional title As Boolean = False) As HtmlColorLabel
        Dim c As New HtmlColorLabel With {.AutoSize = False, .Size = New Size(740, If(title, 30, 44)), .Text = text,
            .BackColor = If(title, 表面色, Color.Transparent), .ForeColor = If(title, Color.YellowGreen, 次字色),
            .Font = If(title, 标题字体, 正文字体), .TextAlign = HtmlColorLabel.TextAlignEnum.MiddleLeft, .Margin = New Padding(3, 3, 3, 3)}
        parent.Controls.Add(c)
        Return c
    End Function

    Private Sub 行标签(parent As Control, text As String)
        Dim c As New HtmlColorLabel With {.Text = text, .AutoSize = True, .ForeColor = 次字色,
            .Font = 正文字体, .Margin = New Padding(4, 9, 2, 3),
            .TextAlign = HtmlColorLabel.TextAlignEnum.MiddleLeft}
        parent.Controls.Add(c)
    End Sub

    Private Function 按钮(parent As Control, text As String, width As Integer, action As Action, Optional accent As Boolean = False) As ModernButton
        Dim c As New ModernButton With {.Text = text, .AutoSize = False, .Size = New Size(width, 32), .BackColor = Color.Transparent,
            .BackColor1 = If(accent, Color.OliveDrab, 表面色), .BorderColor = 表面色, .BorderSize = 0, .BorderRadius = 5,
            .HoverBackColor1 = Color.FromArgb(40, 220, 220, 220), .PressedBackColor1 = Color.FromArgb(80, 220, 220, 220),
            .ForeColor = 正文色, .Font = 正文字体}
        AddHandler c.Click, Sub() action()
        parent.Controls.Add(c)
        Return c
    End Function

    Private Sub 配置开关(c As ModernCheckBox, text As String, parent As Control)
        c.Text = text : c.AutoSize = True : c.BackColor = Color.Transparent : c.ForeColor = Color.Gainsboro
        c.BoxSize = 19 : c.BoxInnerPadding = 5 : c.BoxBorderRadius = 4 : c.BoxBorderSize = 0
        c.BoxCheckedBackColor = Color.OliveDrab : c.BoxUncheckedBackColor = Color.FromArgb(65, 75, 85)
        c.ClickAnywhere = True : c.Font = 正文字体 : c.Margin = New Padding(4, 4, 4, 3)
        parent.Controls.Add(c)
    End Sub

    Private Sub 配置组合(c As ModernComboBox, items As String(), width As Integer, parent As Control)
        c.Items.AddRange(items) : c.Size = New Size(width, 32) : c.SelectedIndex = 0 : c.Font = 正文字体
        c.BackColor = Color.Transparent : c.BackColor1 = 表面色 : c.ForeColor = 正文色
        c.BorderColor = Color.FromArgb(64, 64, 64) : c.BorderColorFocus = Color.OliveDrab : c.BorderSize = 1 : c.BorderRadius = 5
        parent.Controls.Add(c)
    End Sub

    Private Shared Function 数字(lo As Decimal, hi As Decimal, value As Decimal, places As Integer) As ModernNumericUpDown
        Return New ModernNumericUpDown With {.Minimum = CDbl(lo), .Maximum = CDbl(hi), .Value = CDbl(value), .DecimalPlaces = places,
            .Increment = CDbl(If(places > 0, 0.1D, 1D)), .Size = New Size(96, 32), .BackColor = Color.Transparent,
            .BackColor1 = 表面色, .BorderColor = Color.FromArgb(64, 64, 64), .BorderColorFocus = Color.OliveDrab,
            .BorderSize = 1, .BorderRadius = 5, .ForeColor = 正文色}
    End Function

    Private Sub 装饰文本框(c As ModernTextBox)
        c.BackColor = Color.Transparent : c.BackColor1 = 表面色 : c.ForeColor = 正文色 : c.Font = 正文字体
        c.BorderColor = Color.FromArgb(64, 64, 64) : c.BorderColorFocus = Color.OliveDrab : c.BorderSize = 1 : c.BorderRadius = 5
        c.Height = 32
    End Sub

    Private Sub 监听编辑(c As Control, acoustic As Boolean)
        Dim changed As EventHandler = Sub()
                                          If 正在装载 Then Return
                                          If acoustic Then
                                              声学已改 = True
                                          Else
                                              处理已改 = True
                                          End If
                                          草稿状态.Text = $"分支 {If(当前分支 = 0, "A", "B")} 草稿 · 设备{If(处理已改, "待提交", "已读取")} · 声学{If(声学已改, "待提交", "已读取")}"
                                      End Sub
        If TypeOf c Is ModernCheckBox Then
            AddHandler DirectCast(c, ModernCheckBox).CheckedChanged, changed
        ElseIf TypeOf c Is ModernNumericUpDown Then
            AddHandler DirectCast(c, ModernNumericUpDown).ValueChanged, changed
        ElseIf TypeOf c Is ModernComboBox Then
            AddHandler DirectCast(c, ModernComboBox).SelectedIndexChanged, changed
        Else
            AddHandler c.TextChanged, changed
        End If
    End Sub

    Friend Sub 会话已更换()
        当前播放器 = IntPtr.Zero : 当前代 = 0UI : 当前签名 = ""
        当前监听 = Nothing : 当前处理 = Nothing
        处理已读取 = False : 声学已读取 = False : 处理已改 = False : 声学已改 = False
        处理配置号 = 0UI : 声学配置号 = 0UI : 等待处理号 = 0UI : 等待声学号 = 0UI : 等待命令号 = 0UI
        草稿 = New 声航处理草稿() : 声学草稿 = New 声航声学草稿() : 当前分支 = 0
        通道区.SuspendLayout()
        For Each c As Control In 通道区.Controls.Cast(Of Control)().ToArray()
            c.Dispose()
        Next
        通道行.Clear()
        通道区.ResumeLayout()
        装载处理控件() : 装载声学控件()
        路由.Text = "设备处理 · 等待当前 PCM 端点"
        处理状态.Text = "处理状态：离线" : 匹配状态.Text = "同段 RMS 匹配：—" : 延迟状态.Text = "延迟：—"
        分支仪表.Text = 声航设备.分支读数(Nothing)
        声学状态.Text = "声学状态：离线" : 草稿状态.Text = "端点已变更，旧草稿已解除绑定。"
        更新按钮(False, False)
    End Sub

    Friend Sub 刷新()
        If IsDisposed OrElse Disposing Then Return
        Dim player = 取句柄()
        Dim monitor As New 声航监听快照
        If player = IntPtr.Zero OrElse Not 声航监听.读取(player, monitor) OrElse Not monitor.可监听 Then
            If 当前播放器 <> IntPtr.Zero OrElse 当前签名 <> "" Then 会话已更换()
            路由.Text = If(monitor.route = 2UI, "编码直通 · PCM 设备处理不可用", "没有可用 PCM 端点；设备配置可在恢复后读取。")
            分支仪表.Text = 声航设备.分支读数(Nothing)
            Return
        End If
        Dim signature = $"{monitor.generation}:{monitor.设备键}:{monitor.sampleRate}:{monitor.channels}:{monitor.channelMask}"
        If player <> 当前播放器 OrElse Not String.Equals(signature, 当前签名, StringComparison.Ordinal) Then
            会话已更换()
            当前播放器 = player : 当前代 = monitor.generation : 当前签名 = signature : 当前监听 = monitor
            创建通道(CInt(monitor.channels), monitor.channelMask)
            装载草稿()
        End If
        当前监听 = monitor
        路由.Text = $"物理 PCM · {monitor.channels} 路 / {monitor.sampleRate} Hz / mask 0x{monitor.channelMask:X} · 设备 {If(monitor.设备键 = "", "无稳定标识", monitor.设备键)} · 代次 {当前代}"
        Dim s As New 声航设备快照
        Dim processing = 声航设备.读取处理快照(player, s) AndAlso s.generation = 当前代
        If processing Then
            当前处理 = s
            分支仪表.Text = 声航设备.分支读数(s)
            处理状态.Text = 声航设备.摘要(s) & $" · 请求 #{s.requestId} / 已处理 #{s.appliedRequest} / 帧 {s.appliedFrame}"
            Dim states = {"关闭", "测量中", "已锁定", "无效"}
            Dim stateName = If(s.matchState < CUInt(states.Length), states(CInt(Math.Min(s.matchState, 3UI))), "未知")
            匹配状态.Text = $"同段 RMS {stateName} · 段 {s.segment} / {s.measuredFrames} 帧 · 增益 A {s.matchGainDb(0):0.00} / B {s.matchGainDb(1):0.00} dB · {声航设备.匹配原因(s.invalidReason)}"
            Dim rate = Math.Max(1UI, s.sampleRate)
            延迟状态.Text = $"公共延迟 {CDbl(s.commonLatencyFrames) * 1000 / rate:0.00} ms · 分支 A/B {s.branchLatencyFrames(0)}/{s.branchLatencyFrames(1)} 帧 · 对齐 {s.alignmentFrames(0)}/{s.alignmentFrames(1)} · 相对箱延迟 {s.relativeDelayFrames(0)}/{s.relativeDelayFrames(1)} 帧（不重复计入公共延迟）"
            If 等待处理号 <> 0UI Then
                If s.failedRequest = 等待处理号 Then
                    报告($"设备处理请求 #{等待处理号} 准备失败，原配置保留。请检查 FIR 格式、采样率、声道数和声明延迟。")
                    等待处理号 = 0UI
                ElseIf s.appliedRequest >= 等待处理号 Then
                    处理配置号 = 等待处理号 : 等待处理号 = 0UI
                    报告("设备处理配置已进入 PCM 处理；设备队列仍可能保留此前已提交的帧。")
                End If
            End If
            If 等待命令号 <> 0UI AndAlso s.appliedRequest >= 等待命令号 Then
                等待命令号 = 0UI
                报告("处理命令已在 PCM 块边界应用。")
            End If
            If 处理已读取 AndAlso s.preparingRequest = 0UI AndAlso s.requestId > 处理配置号 AndAlso 处理已改 Then
                草稿状态.Text = "设备状态修订已变化；当前编辑草稿保留，应用将以当前端点重新校验。"
            End If
        Else
            分支仪表.Text = 声航设备.分支读数(Nothing)
            处理状态.Text = "当前内核未提供设备处理 v1 接口，或端点尚未准备。"
            匹配状态.Text = "同段 RMS 匹配：不可用" : 延迟状态.Text = "延迟：—"
        End If
        Dim a As New 声航声学快照
        Dim acoustics = 声航设备.读取声学快照(player, a) AndAlso a.generation = 当前代
        If acoustics Then
            Dim reason = 声航设备.读取文本(a.reason)
            声学状态.Text = $"SOFA 请求/准备/实际 {a.sofaRequested}/{a.sofaReady}/{a.sofaActive} · 请求 #{a.requestId} / 已准备 #{a.appliedRequest} / 工作 #{a.preparingRequest} / 失败 #{a.failedRequest} · {If(a.sofaReprepareRequired <> 0UI, "需要重新准备 · ", "")}{reason}" &
                $" · 姿态 {a.yawDegrees:0.#}/{a.pitchDegrees:0.#}/{a.rollDegrees:0.#}°"
            If 等待声学号 <> 0UI Then
                If a.failedRequest = 等待声学号 Then
                    报告($"声学请求 #{等待声学号} 准备失败：{reason}") : 等待声学号 = 0UI
                ElseIf a.appliedRequest >= 等待声学号 AndAlso a.preparingRequest = 0UI Then
                    声学配置号 = 等待声学号 : 等待声学号 = 0UI
                    报告($"声学配置已准备；SOFA 实际启用为 {a.sofaActive}。{reason}")
                End If
            End If
        Else
            声学状态.Text = "当前内核未提供 SOFA / 手动姿态 v1 接口，或声学会话尚未准备。"
        End If
        If (Not 处理已读取 AndAlso processing) OrElse (Not 声学已读取 AndAlso acoustics) Then 装载草稿()
        更新按钮(processing, acoustics)
    End Sub

    Private Sub 更新按钮(processing As Boolean, acoustics As Boolean)
        应用处理.Enabled = processing AndAlso 等待处理号 = 0UI
        应用声学.Enabled = acoustics AndAlso 等待声学号 = 0UI
        A路.Enabled = processing AndAlso 当前处理.enabled <> 0UI AndAlso 当前处理.preparingRequest = 0UI
        B路.Enabled = A路.Enabled
        开始匹配.Enabled = A路.Enabled
        锁定匹配.Enabled = 开始匹配.Enabled AndAlso 当前处理.matchState = 1UI
        清除匹配.Enabled = A路.Enabled
        保存Profile.Enabled = 处理已读取 AndAlso 声学已读取 AndAlso 当前监听.设备键 <> ""
        导入Profile.Enabled = processing AndAlso 当前监听.channels > 0UI
        A路.BackColor1 = If(processing AndAlso 当前处理.targetBranch = 0UI, Color.OliveDrab, 表面色)
        B路.BackColor1 = If(processing AndAlso 当前处理.targetBranch = 1UI, Color.OliveDrab, 表面色)
    End Sub

    Private Sub 创建通道(channels As Integer, mask As UInteger)
        Dim names As New List(Of String)()
        For bit = 0 To 31
            If (mask And (1UI << bit)) <> 0UI Then names.Add(If(bit < 扬声器名.Length, 扬声器名(Math.Min(bit, 扬声器名.Length - 1)), $"bit{bit}"))
        Next
        通道区.SuspendLayout()
        For i = 0 To channels - 1
            Dim row As New FlowLayoutPanel With {.AutoSize = True, .WrapContents = False, .Margin = New Padding(0, 1, 0, 1)}
            Dim label As New HtmlColorLabel With {.Text = $"{i + 1:00}  {If(names.Count = channels, names(i), "PCM")}", .Width = 85, .Height = 28, .ForeColor = Color.Gainsboro, .Font = 正文字体, .TextAlign = HtmlColorLabel.TextAlignEnum.MiddleLeft}
            row.Controls.Add(label)
            Dim item As New 物理行 With {.Trim = 数字(-60, 12, 0, 1), .Delay = 数字(0, 500, 0, 1), .Polarity = New ModernCheckBox(), .Small = New ModernCheckBox(),
                .Subwoofer = New ModernCheckBox(), .MuteSub = New ModernCheckBox(), .OriginalLfe = New ModernCheckBox()}
            row.Controls.Add(item.Trim) : row.Controls.Add(item.Delay)
            配置开关(item.Polarity, "反转", row) : 配置开关(item.Small, "小箱", row) : 配置开关(item.Subwoofer, "Sub", row)
            配置开关(item.MuteSub, "静音", row) : 配置开关(item.OriginalLfe, "LFE", row)
            For Each c As Control In New Control() {item.Trim, item.Delay, item.Polarity, item.Small, item.Subwoofer, item.MuteSub, item.OriginalLfe}
                监听编辑(c, False)
            Next
            通道行.Add(item) : 通道区.Controls.Add(row)
        Next
        通道区.ResumeLayout()
    End Sub

    Private Sub 装载草稿()
        If 当前播放器 = IntPtr.Zero OrElse 当前监听.sampleRate = 0UI Then Return
        Dim processing As 声航处理草稿 = Nothing, acoustic As 声航声学草稿 = Nothing
        If Not 处理已读取 AndAlso 声航设备.读取处理配置(当前播放器, 当前监听.sampleRate, processing) Then
            草稿 = processing : 处理已读取 = True : 处理已改 = False
            装载处理控件()
            Dim s As New 声航设备快照
            If 声航设备.读取处理快照(当前播放器, s) Then 处理配置号 = s.requestId
        End If
        If Not 声学已读取 AndAlso 声航设备.读取声学配置(当前播放器, acoustic) Then
            声学草稿 = acoustic : 声学已读取 = True : 声学已改 = False
            装载声学控件()
            Dim s As New 声航声学快照
            If 声航设备.读取声学快照(当前播放器, s) Then 声学配置号 = s.requestId
        End If
        草稿状态.Text = "草稿已读取；仪表刷新不覆盖当前编辑。"
    End Sub

    Private Shared Sub 填数(c As ModernNumericUpDown, value As Single)
        If Not Single.IsFinite(value) Then Return
        c.Value = Math.Clamp(CDbl(value), c.Minimum, c.Maximum)
    End Sub

    Private Sub 装载处理控件()
        正在装载 = True
        Try
            启用.Checked = 草稿.Enabled : 填数(淡化, 草稿.FadeMs) : 填数(窗长, 草稿.MinimumMatchMs) : 填数(余量, 草稿.HeadroomDb)
            分支选择.SelectedIndex = 当前分支
            装载分支()
        Finally
            正在装载 = False
        End Try
    End Sub

    Private Sub 装载分支()
        Dim b = 草稿.Branches(当前分支)
        矩阵开关.Checked = b.MatrixEnabled : 布局确认.Checked = b.LayoutConfirmed
        填数(分频, b.CrossoverHz) : 填数(重定向, b.RedirectedGainDb) : 填数(原始LFE, b.LfeGainDb)
        FIR开关.Checked = b.FirEnabled : FIR路径.Text = b.FirPath : 填数(FIR延迟, b.FirDelayFrames)
        For i = 0 To 通道行.Count - 1
            Dim row = 通道行(i), bit = 1UI << i
            填数(row.Trim, b.TrimDb(i)) : 填数(row.Delay, b.DelayMs(i))
            row.Polarity.Checked = (b.PolarityMask And bit) <> 0UI : row.Small.Checked = (b.SmallMask And bit) <> 0UI
            row.Subwoofer.Checked = (b.SubwooferMask And bit) <> 0UI : row.MuteSub.Checked = (b.SubwooferMuteMask And bit) <> 0UI
            row.OriginalLfe.Checked = (b.LfeInputMask And bit) <> 0UI
        Next
    End Sub

    Private Sub 装载声学控件()
        正在装载 = True
        Try
            SOFA开关.Checked = 声学草稿.SofaEnabled : SOFA路径.Text = 声学草稿.SofaPath
            填数(偏航, 声学草稿.Yaw) : 填数(俯仰, 声学草稿.Pitch) : 填数(横滚, 声学草稿.Roll)
        Finally
            正在装载 = False
        End Try
    End Sub

    Private Sub 收集处理()
        草稿.Enabled = 启用.Checked : 草稿.FadeMs = CSng(淡化.Value) : 草稿.MinimumMatchMs = CSng(窗长.Value) : 草稿.HeadroomDb = CSng(余量.Value)
        Dim b = 草稿.Branches(当前分支)
        b.MatrixEnabled = 矩阵开关.Checked : b.LayoutConfirmed = 布局确认.Checked
        b.CrossoverHz = CSng(分频.Value) : b.RedirectedGainDb = CSng(重定向.Value) : b.LfeGainDb = CSng(原始LFE.Value)
        b.FirEnabled = FIR开关.Checked : b.FirPath = FIR路径.Text.Trim() : b.FirDelayFrames = CUInt(FIR延迟.Value)
        b.PolarityMask = 0UI : b.SmallMask = 0UI : b.SubwooferMask = 0UI : b.SubwooferMuteMask = 0UI : b.LfeInputMask = 0UI
        For i = 0 To 通道行.Count - 1
            Dim row = 通道行(i), bit = 1UI << i
            b.TrimDb(i) = CSng(row.Trim.Value) : b.DelayMs(i) = CSng(row.Delay.Value)
            If row.Polarity.Checked Then b.PolarityMask = b.PolarityMask Or bit
            If row.Small.Checked Then b.SmallMask = b.SmallMask Or bit
            If row.Subwoofer.Checked Then b.SubwooferMask = b.SubwooferMask Or bit
            If row.MuteSub.Checked Then b.SubwooferMuteMask = b.SubwooferMuteMask Or bit
            If row.OriginalLfe.Checked Then b.LfeInputMask = b.LfeInputMask Or bit
        Next
    End Sub

    Private Sub 收集声学()
        声学草稿 = New 声航声学草稿 With {.SofaEnabled = SOFA开关.Checked, .SofaPath = SOFA路径.Text.Trim(), .Yaw = CSng(偏航.Value),
            .Pitch = CSng(俯仰.Value), .Roll = CSng(横滚.Value)}
    End Sub

    Private Sub 切换编辑分支(sender As Object, e As EventArgs)
        If 正在装载 OrElse 分支选择.SelectedIndex < 0 Then Return
        收集处理()
        当前分支 = 分支选择.SelectedIndex
        正在装载 = True
        Try
            装载分支()
        Finally
            正在装载 = False
        End Try
        草稿状态.Text = $"正在编辑 {If(当前分支 = 0, "A", "B")} 分支；监听 A/B 由上方独立按钮切换。"
    End Sub

    Private Function 核对端点() As Boolean
        Dim monitor As New 声航监听快照
        If 当前播放器 = IntPtr.Zero OrElse 当前播放器 <> 取句柄() OrElse Not 声航监听.读取(当前播放器, monitor) OrElse
           monitor.generation <> 当前代 OrElse Not monitor.可监听 OrElse
           $"{monitor.generation}:{monitor.设备键}:{monitor.sampleRate}:{monitor.channels}:{monitor.channelMask}" <> 当前签名 Then
            刷新()
            报告("端点已变化，请在新端点上重新核对配置。")
            Return False
        End If
        当前监听 = monitor
        Return True
    End Function

    Private Sub 提交处理()
        If Not 核对端点() Then Return
        收集处理()
        Dim message As String = "", receipt As UInteger
        If 声航设备.提交处理(当前播放器, 当前代, 草稿, receipt, message) Then
            等待处理号 = receipt : 处理已改 = False
        End If
        报告(message)
        刷新()
    End Sub

    Private Sub 提交声学()
        If Not 核对端点() Then Return
        收集声学()
        Dim message As String = "", receipt As UInteger
        If 声航设备.提交声学(当前播放器, 当前代, 声学草稿, receipt, message) Then
            等待声学号 = receipt : 声学已改 = False
        End If
        报告(message)
        刷新()
    End Sub

    Private Sub 发送命令(action As UInteger, value As UInteger)
        If Not 核对端点() Then Return
        Dim message As String = "", receipt As UInteger
        If 声航设备.应用命令(当前播放器, 当前代, action, value, receipt, message) Then 等待命令号 = receipt
        报告(message)
        刷新()
    End Sub

    Private Sub 设置矩阵(preset As Integer)
        If preset <> 0 AndAlso 通道行.Count <> 2 Then
            报告("左右互换与双路 Mono 预设仅适用于立体声物理端点；其他布局请导入明确系数的矩阵。")
            Return
        End If
        收集处理()
        Dim m = 声航设备.单位矩阵()
        If preset = 1 Then
            m(0) = 0 : m(1) = 1 : m(24) = 1 : m(25) = 0
        ElseIf preset = 2 Then
            m(0) = 0.5F : m(1) = 0.5F : m(24) = 0.5F : m(25) = 0.5F
        End If
        草稿.Branches(当前分支).Matrix = m : 矩阵开关.Checked = True : 处理已改 = True
        报告(If(preset = 0, "单位矩阵", If(preset = 1, "左右互换（L↔R）", "Mono（L+R 各 −6.02 dB，输出到 L/R）")) & " 已写入当前草稿，尚未提交。")
    End Sub

    Private Sub 复制分支()
        收集处理()
        Dim json = JsonSerializer.Serialize(草稿.Branches(当前分支))
        草稿.Branches(1 - 当前分支) = JsonSerializer.Deserialize(Of 声航设备分支)(json)
        处理已改 = True
        报告("已将当前静态配置复制到另一分支草稿，尚未提交。")
    End Sub

    Private Sub 选择FIR()
        Using dialog As New OpenFileDialog With {.Title = "选择已设计的校正 FIR WAV", .Filter = "WAV FIR|*.wav|全部文件|*.*", .CheckFileExists = True}
            If dialog.ShowDialog(Me) = DialogResult.OK Then FIR路径.Text = dialog.FileName
        End Using
    End Sub

    Private Sub 打开听者库()
        Try
            Dim signature = 当前签名, generation = 当前代
            Using dialog As New HrtfProfiles(取句柄)
                If dialog.ShowDialog(Me) <> DialogResult.OK OrElse IsDisposed Then Return
                If signature <> 当前签名 OrElse generation <> 当前代 Then
                    报告("监听端点已变化，请重新选择模型。")
                    Return
                End If
                Dim model = dialog.SelectedModel
                SOFA路径.Text = model.FilePath
                SOFA开关.Checked = model.Id <> HrtfLibrary.BasicId
                声学已改 = True
                报告("已写入声学草稿，点击「应用声学设置」后生效。")
            End Using
        Catch ex As Exception
            MessageBox.Show(Me, ex.Message, "无法打开个人声学档案", MessageBoxButtons.OK, MessageBoxIcon.Warning)
        End Try
    End Sub

    Private Sub 选择SOFA()
        Using dialog As New OpenFileDialog With {.Title = "选择本地 SOFA 数据", .Filter = "SOFA|*.sofa|全部文件|*.*", .CheckFileExists = True}
            If dialog.ShowDialog(Me) = DialogResult.OK Then SOFA路径.Text = dialog.FileName
        End Using
    End Sub

    Private Sub 读矩阵()
        Using dialog As New OpenFileDialog With {.Title = "导入 24×24 行优先矩阵 JSON", .Filter = "JSON|*.json", .CheckFileExists = True}
            If dialog.ShowDialog(Me) <> DialogResult.OK Then Return
            Try
                Dim m = 声航设备.导入矩阵(dialog.FileName)
                收集处理()
                草稿.Branches(当前分支).Matrix = m : 矩阵开关.Checked = True : 处理已改 = True
                报告("矩阵已完整校验并导入当前草稿；应用前可先导出复核。")
            Catch ex As Exception When 可报告(ex)
                报告("矩阵导入失败：" & ex.Message)
            End Try
        End Using
    End Sub

    Private Sub 写矩阵()
        Using dialog As New SaveFileDialog With {.Title = "导出当前分支 24×24 矩阵", .Filter = "JSON|*.json", .DefaultExt = "json"}
            If dialog.ShowDialog(Me) <> DialogResult.OK Then Return
            Try
                收集处理()
                声航设备.导出矩阵(dialog.FileName, 草稿.Branches(当前分支).Matrix)
                报告("已导出当前矩阵草稿；未改变播放配置。")
            Catch ex As Exception When 可报告(ex)
                报告("矩阵导出失败：" & ex.Message)
            End Try
        End Using
    End Sub

    Private Sub 写Profile()
        If Not 核对端点() Then Return
        收集处理() : 收集声学()
        Try
            Dim profile = 声航设备.档案(草稿, 声学草稿, 当前监听)
            Using dialog As New SaveFileDialog With {.Title = "保存当前设备 Profile", .Filter = "JSON Profile|*.json", .DefaultExt = "json", .FileName = "声航-" & 当前监听.设备键 & ".json"}
                If dialog.ShowDialog(Me) <> DialogResult.OK Then Return
                声航设备.保存档案(dialog.FileName, profile)
            End Using
            报告("设备 Profile 已原子保存；不保存处理启用、A/B 选择、匹配、音量或测试。")
        Catch ex As Exception When 可报告(ex)
            报告("Profile 保存失败：" & ex.Message)
        End Try
    End Sub

    Private Sub 读Profile()
        If Not 核对端点() Then Return
        Using dialog As New OpenFileDialog With {.Title = "导入设备 Profile 为可审查草稿", .Filter = "JSON Profile|*.json", .CheckFileExists = True}
            If dialog.ShowDialog(Me) <> DialogResult.OK Then Return
            Try
                If Not 核对端点() Then Return
                Dim mismatch As Boolean
                Dim p = 声航设备.读取档案(dialog.FileName, 当前监听, mismatch)
                草稿 = New 声航处理草稿 With {.Enabled = False, .Branches = p.Branches, .FadeMs = p.FadeMs, .MinimumMatchMs = p.MinimumMatchMs, .HeadroomDb = p.HeadroomDb}
                声学草稿 = p.Acoustics : 当前分支 = 0
                装载处理控件() : 装载声学控件()
                处理已读取 = True : 声学已读取 = True : 处理已改 = True : 声学已改 = True
                报告(If(mismatch, "设备或格式不匹配：已撤销物理 trim/delay/极性/低频、矩阵启用与 FIR 启用；须重新核对映射。", "Profile 与当前设备格式匹配。") & " 已载入草稿，尚未提交或启用。")
            Catch ex As Exception When 可报告(ex)
                报告("Profile 导入失败：" & ex.Message)
            End Try
        End Using
    End Sub

    Private Sub 重新读取()
        If Not 核对端点() Then Return
        处理已读取 = False : 声学已读取 = False
        装载草稿()
        报告("已主动读取当前配置并替换编辑草稿。")
    End Sub

    Private Sub 报告(message As String)
        反馈.Text = message
        RaiseEvent 操作反馈(message)
    End Sub

    Private Shared Function 可报告(ex As Exception) As Boolean
        Return TypeOf ex Is IOException OrElse TypeOf ex Is InvalidDataException OrElse TypeOf ex Is UnauthorizedAccessException OrElse TypeOf ex Is JsonException OrElse
            TypeOf ex Is ArgumentException OrElse TypeOf ex Is OverflowException OrElse TypeOf ex Is NotSupportedException
    End Function

    Protected Overrides Sub Dispose(disposing As Boolean)
        If disposing Then
            正文字体.Dispose() : 标题字体.Dispose()
        End If
        MyBase.Dispose(disposing)
    End Sub
End Class
