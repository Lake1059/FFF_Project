Imports System.ComponentModel
Imports System.Drawing.Drawing2D

''' <summary>声航二级窗口：只读舞台 + IAMF 元素增益。授权模块态只显示模块自报场景。</summary>
Friend NotInheritable Class Form声航
    Inherits Form

    Private ReadOnly 读取场景 As Func(Of 声航场景)
    Private ReadOnly 应用增益 As Action(Of UInteger, Single)
    Private ReadOnly 渲染 As 声航渲染接口
    Private ReadOnly 舞台 As New 声航舞台控件()
    Private ReadOnly 选项卡 As New LakeUI.ModernTabControl()
    Friend ReadOnly 渲染页控件 As New 声航渲染页()
    Friend ReadOnly 设备页控件 As 声航设备处理
    Private ReadOnly 路由标签 As New Label()
    Friend ReadOnly 元素列表 As New LakeUI.ModernListBox()
    Private ReadOnly 增益标签 As New Label()
    Friend ReadOnly 增益条 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 独奏开关 As New LakeUI.ModernCheckBox()
    Friend ReadOnly 静音开关 As New LakeUI.ModernCheckBox()
    Friend ReadOnly 元素电平标签 As New Label()
    Friend ReadOnly 元素电平条 As New LakeUI.ExcellentProgressBar()
    Private ReadOnly 提示标签 As New Label()
    Private ReadOnly 状态标签 As New Label()
    Private ReadOnly 刷新计时器 As New Timer()
    Private 正在刷新 As Boolean
    Private 正在拖动增益 As Boolean
    Private 正在刷新监听 As Boolean
    Private 操作显示至 As Long
    Private 待确认呈现 As UInteger?
    Private 呈现期限 As Long
    Private ReadOnly 本窗独奏 As New HashSet(Of UInteger)()
    Private ReadOnly 本窗静音 As New HashSet(Of UInteger)()
    Private ReadOnly 取播放器 As Func(Of IntPtr)
    Private ReadOnly 读取主音量 As Func(Of Single)
    Private ReadOnly 写入主音量 As Func(Of Single, Boolean)
    Private ReadOnly 监听页控件 As 声航监听页
    Private ReadOnly 主音量标签 As New Label()
    Friend ReadOnly 主音量条 As New LakeUI.ExcellentTrackBar()
    Private ReadOnly 参考标签 As New Label()
    Private ReadOnly 输出峰值标签 As New Label()
    Private ReadOnly 输出峰值条 As New LakeUI.ExcellentProgressBar()
    Private ReadOnly 保存参考按钮 As New LakeUI.ModernButton()
    Private ReadOnly 召回参考按钮 As New LakeUI.ModernButton()
    Private ReadOnly 底栏DIM As New LakeUI.ModernButton()
    Private ReadOnly 底栏CUT As New LakeUI.ModernButton()
    Private ReadOnly 底栏Mono As New LakeUI.ModernButton()
    Private ReadOnly 底栏旁路 As New LakeUI.ModernButton()
    Private ReadOnly 底栏旁路回执 As New Label()
    Private ReadOnly 底栏清独听 As New LakeUI.ModernButton()
    Private ReadOnly 底栏计时器 As New Global.System.Windows.Forms.Timer With {.Interval = 100}
    Private ReadOnly REF计时器 As New Global.System.Windows.Forms.Timer With {.Interval = 20}
    Private ReadOnly 底栏区间读取 As New 声航区间读取器()
    Private 正在刷新主音量 As Boolean
    Private 正在拖动主音量 As Boolean
    Private 底栏播放器 As IntPtr
    Private 底栏代次 As UInteger
    Private 底栏设备键 As String = String.Empty
    Private REF播放器 As IntPtr
    Private REF代次 As UInteger
    Private REF设备键 As String = String.Empty
    Private REF开始时间 As Long
    Private REF起点, REF终点, REF原参考, REF上次写入 As Single
    Private 已退出监听 As Boolean
    <DesignerSerializationVisibility(DesignerSerializationVisibility.Hidden)>
    Friend Property 允许测试 As Func(Of Boolean)
    Private 当前场景 As 声航场景
    Private 当前元素 As 声航源
    Private 当前元素电平 As 声航元素电平
    Private 当前元素电平列表 As IReadOnlyList(Of 声航元素电平)
    Private 当前元素响度 As 声航元素响度

    Friend Sub New(读取场景值 As Func(Of 声航场景),
                   应用增益值 As Action(Of UInteger, Single))
        Me.New(读取场景值, 应用增益值, Nothing)
    End Sub

    Friend Sub New(读取场景值 As Func(Of 声航场景),
                   应用增益值 As Action(Of UInteger, Single),
                   渲染值 As 声航渲染接口,
                   Optional 取句柄 As Func(Of IntPtr) = Nothing,
                   Optional 当前文件 As Func(Of String) = Nothing,
                   Optional 跳转 As Action(Of Double) = Nothing,
                   Optional 读取主音量值 As Func(Of Single) = Nothing,
                   Optional 写入主音量值 As Func(Of Single, Boolean) = Nothing)
        ArgumentNullException.ThrowIfNull(读取场景值)
        ArgumentNullException.ThrowIfNull(应用增益值)
        读取场景 = 读取场景值
        应用增益 = 应用增益值
        渲染 = 渲染值

        取播放器 = 取句柄
        读取主音量 = 读取主音量值
        写入主音量 = 写入主音量值
        If 取播放器 IsNot Nothing Then
            监听页控件 = New 声航监听页(取播放器) With {.Dock = DockStyle.Fill}
            AddHandler 监听页控件.操作反馈, AddressOf 报告操作
            设备页控件 = New 声航设备处理(取播放器) With {.Dock = DockStyle.Fill}
            AddHandler 设备页控件.操作反馈, AddressOf 报告操作
        End If
        Text = "声航 · 专业监听"
        BackColor = Color.FromArgb(14, 17, 22)
        ForeColor = Color.White
        StartPosition = FormStartPosition.CenterParent
        AutoScaleDimensions = New SizeF(96.0F, 96.0F)
        AutoScaleMode = AutoScaleMode.Dpi
        MinimumSize = New Size(760, 520)
        Size = New Size(980, 640)
        DoubleBuffered = True
        Font = New Font("Microsoft YaHei UI", 9.0F)
        修正动画计时器()

        构建界面(当前文件, 跳转)
        构建底栏()
        AddHandler 底栏计时器.Tick, Sub() 刷新底栏()
        AddHandler REF计时器.Tick, Sub() 推进REF()
        渲染页控件.测试许可 = Function() 允许测试 IsNot Nothing AndAlso 允许测试.Invoke()
        AddHandler 渲染页控件.操作反馈, AddressOf 报告操作
        AddHandler Deactivate, Sub()
                                   监听页控件?.结束临时独听()
                                   REF计时器.Stop()
                                   撤销活动测试()
                               End Sub
        AddHandler VisibleChanged, Sub()
                                       监听页控件?.同步可见性(Visible)
                                       If Not Visible Then
                                           监听页控件?.结束临时独听()
                                           REF计时器.Stop()
                                           底栏计时器.Stop()
                                           底栏区间读取.清除()
                                           撤销活动测试()
                                       ElseIf IsHandleCreated AndAlso Not IsDisposed AndAlso Not Disposing Then
                                           刷新底栏()
                                           底栏计时器.Start()
                                       End If
                                   End Sub
        AddHandler HandleDestroyed, Sub()
                                        底栏计时器.Stop()
                                        底栏区间读取.清除()
                                    End Sub
        AddHandler HandleCreated, Sub()
                                      If Visible AndAlso Not IsDisposed AndAlso Not Disposing Then
                                          刷新底栏()
                                          底栏计时器.Start()
                                      End If
                                  End Sub
        AddHandler FormClosed, Sub() 退出监听()
        AddHandler 渲染页控件.配置提交, AddressOf 提交渲染配置
        AddHandler 渲染页控件.电平重置请求, AddressOf 重置渲染电平
        AddHandler 渲染页控件.响度重置请求, AddressOf 重置渲染响度
        AddHandler 渲染页控件.Iamf归一化请求, AddressOf 提交Iamf归一化
        AddHandler 渲染页控件.Iamf呈现请求, AddressOf 提交Iamf呈现
        AddHandler 渲染页控件.扬声器校准请求, AddressOf 提交扬声器校准
        AddHandler 渲染页控件.扬声器校准重置请求, AddressOf 重置扬声器校准
        AddHandler 渲染页控件.扬声器测试请求, AddressOf 提交扬声器测试
        刷新计时器.Interval = 300
        AddHandler 刷新计时器.Tick, Sub() 刷新场景()
        AddHandler Shown, Sub()
                              刷新场景()
                              刷新底栏()
                              刷新计时器.Start()
                              底栏计时器.Start()
                          End Sub
        AddHandler FormClosed, Sub()
                                  刷新计时器.Stop()
                                  底栏计时器.Stop()
                                  REF计时器.Stop()
                              End Sub
    End Sub

    Private Sub 构建界面(当前文件 As Func(Of String), 跳转 As Action(Of Double))
        选项卡.Dock = DockStyle.Fill
        选项卡.Margin = New Padding(0)
        选项卡.TabStripHeight = 36
        选项卡.TabStripBackColor = Color.FromArgb(14, 17, 22)
        选项卡.ContentBackColor = Color.FromArgb(14, 17, 22)
        选项卡.ContentBorderWidth = 0
        选项卡.TabStripPadding = New Padding(12, 4, 12, 0)
        选项卡.TabItemMinWidth = 92
        选项卡.TabItemSpacing = 4
        选项卡.TabItemBorderRadius = 6
        选项卡.TabItemForeColor = Color.FromArgb(150, 160, 172)
        选项卡.TabItemSelectedForeColor = Color.FromArgb(235, 240, 245)
        选项卡.TabItemSelectedBackColor = Color.FromArgb(40, 220, 220, 220)
        选项卡.TabItemHoverBackColor = Color.FromArgb(20, 220, 220, 220)
        选项卡.IndicatorColor = Color.FromArgb(120, 235, 240)
        选项卡.IndicatorHeight = 2
        选项卡.IndicatorPadding = 12
        Controls.Add(选项卡)

        Dim 场景容器 As New Panel With {
            .Dock = DockStyle.Fill,
            .BackColor = Color.FromArgb(14, 17, 22),
            .Margin = New Padding(0)
        }

        舞台.Dock = DockStyle.Fill
        舞台.Margin = New Padding(0)
        场景容器.Controls.Add(舞台)

        Dim 侧栏 As New TableLayoutPanel With {
            .Dock = DockStyle.Right,
            .Width = 300,
            .Padding = New Padding(18, 18, 18, 18),
            .BackColor = Color.FromArgb(20, 24, 30),
            .ColumnCount = 1,
            .RowCount = 10
        }
        侧栏.ColumnStyles.Add(New ColumnStyle(SizeType.Percent, 100.0F))
        侧栏.RowStyles.Add(New RowStyle(SizeType.Absolute, 40.0F))
        侧栏.RowStyles.Add(New RowStyle(SizeType.Absolute, 28.0F))
        侧栏.RowStyles.Add(New RowStyle(SizeType.Absolute, 26.0F))
        侧栏.RowStyles.Add(New RowStyle(SizeType.Absolute, 130.0F))
        侧栏.RowStyles.Add(New RowStyle(SizeType.Absolute, 34.0F))
        侧栏.RowStyles.Add(New RowStyle(SizeType.Absolute, 26.0F))
        侧栏.RowStyles.Add(New RowStyle(SizeType.Absolute, 42.0F))
        侧栏.RowStyles.Add(New RowStyle(SizeType.Absolute, 44.0F))
        侧栏.RowStyles.Add(New RowStyle(SizeType.Absolute, 26.0F))
        侧栏.RowStyles.Add(New RowStyle(SizeType.Percent, 100.0F))
        场景容器.Controls.Add(侧栏)

        If 取播放器 IsNot Nothing Then
            选项卡.Items.Add(New LakeUI.ModernTabControl.ModernTab("监听") With {
                .BoundControl = 监听页控件})
        End If
        渲染页控件.Dock = DockStyle.Fill
        选项卡.Items.Add(New LakeUI.ModernTabControl.ModernTab("场景") With {
            .BoundControl = 场景容器
        })
        选项卡.Items.Add(New LakeUI.ModernTabControl.ModernTab("渲染") With {
            .BoundControl = 渲染页控件
        })
        If 设备页控件 IsNot Nothing Then
            选项卡.Items.Add(New LakeUI.ModernTabControl.ModernTab("设备处理") With {
                .BoundControl = 设备页控件
            })
        End If
        If 取播放器 IsNot Nothing Then
            选项卡.Items.Add(New LakeUI.ModernTabControl.ModernTab("分析") With {
                .BoundControl = New 声航分析页(取播放器) With {.Dock = DockStyle.Fill}})
            选项卡.Items.Add(New LakeUI.ModernTabControl.ModernTab("节目检查") With {
                .BoundControl = New 声航节目检查(当前文件, 跳转) With {.Dock = DockStyle.Fill}})
        End If
        选项卡.SelectedIndex = 0

        状态标签.Dock = DockStyle.Bottom
        状态标签.Height = 30
        状态标签.TextAlign = ContentAlignment.MiddleLeft
        状态标签.Padding = New Padding(18, 0, 0, 0)
        状态标签.ForeColor = Color.FromArgb(150, 160, 172)
        状态标签.Text = "等待场景…"
        Controls.Add(状态标签)

        Dim 标题 As New Label With {
            .Dock = DockStyle.Fill,
            .Margin = New Padding(0),
            .Text = "空间场景",
            .TextAlign = ContentAlignment.MiddleLeft,
            .Font = New Font("Microsoft YaHei UI", 14.0F, FontStyle.Bold),
            .ForeColor = Color.FromArgb(120, 235, 240)
        }
        侧栏.Controls.Add(标题, 0, 0)

        路由标签.Dock = DockStyle.Fill
        路由标签.Margin = New Padding(0)
        路由标签.TextAlign = ContentAlignment.MiddleLeft
        路由标签.Text = "无空间内容"
        路由标签.ForeColor = Color.FromArgb(170, 180, 192)
        侧栏.Controls.Add(路由标签, 0, 1)

        Dim 列表标题 As New Label With {
            .Dock = DockStyle.Fill,
            .Margin = New Padding(0),
            .Text = "场景源",
            .TextAlign = ContentAlignment.MiddleLeft,
            .ForeColor = Color.FromArgb(200, 210, 220)
        }
        侧栏.Controls.Add(列表标题, 0, 2)

        元素列表.Dock = DockStyle.Fill
        元素列表.Margin = New Padding(0)
        元素列表.BackColor = Color.Transparent
        元素列表.BackColor1 = Color.FromArgb(20, 24, 30)
        元素列表.BorderColor = Color.FromArgb(38, 46, 56)
        元素列表.BorderSize = 0
        元素列表.BorderRadius = 8
        元素列表.ItemHeight = 30
        元素列表.ItemPaddingLeft = 10
        元素列表.ItemHoverColor = Color.FromArgb(20, 220, 220, 220)
        元素列表.ItemSelectedColor = Color.FromArgb(40, 220, 220, 220)
        元素列表.ForeColor = Color.FromArgb(220, 228, 236)
        元素列表.Font = New Font("Microsoft YaHei UI", 9.0F)
        AddHandler 元素列表.SelectedIndexChanged, AddressOf 选择变化
        侧栏.Controls.Add(元素列表, 0, 3)

        Dim 监听条 As New FlowLayoutPanel With {
            .Dock = DockStyle.Fill,
            .Margin = New Padding(0),
            .Padding = New Padding(0, 2, 0, 0),
            .BackColor = Color.Transparent,
            .FlowDirection = FlowDirection.LeftToRight,
            .WrapContents = False
        }
        配置监听开关(独奏开关, "S 独奏")
        配置监听开关(静音开关, "M 静音")
        监听条.Controls.Add(独奏开关)
        监听条.Controls.Add(静音开关)
        侧栏.Controls.Add(监听条, 0, 4)

        增益标签.Dock = DockStyle.Fill
        增益标签.Margin = New Padding(0)
        增益标签.TextAlign = ContentAlignment.MiddleLeft
        增益标签.Text = "元素增益 0.0 dB"
        增益标签.ForeColor = Color.FromArgb(200, 210, 220)
        侧栏.Controls.Add(增益标签, 0, 5)

        增益条.Dock = DockStyle.Fill
        增益条.Margin = New Padding(0)
        增益条.Minimum = -24.0R
        增益条.Maximum = 12.0R
        增益条.SmallChange = 0.1R
        增益条.LargeChange = 0.6R
        增益条.Value = 0.0R
        增益条.Enabled = False
        增益条.TrackColor = Color.FromArgb(120, 255, 255, 255)
        增益条.TrackFillColor = Color.Transparent
        增益条.TrackThickness = 6
        增益条.TrackRadius = 3
        增益条.ThumbColor = Color.OliveDrab
        增益条.ThumbBorderWidth = 0
        增益条.ThumbWidth = 38
        增益条.ThumbHeight = 28
        增益条.ThumbTextMode = LakeUI.ExcellentTrackBar.ThumbTextModeEnum.Value
        增益条.ThumbTextDecimalPlaces = 1
        增益条.ThumbTextColor = Color.White
        AddHandler 增益条.MouseDown, Sub() 正在拖动增益 = True
        AddHandler 增益条.ValueChanged, AddressOf 增益变化
        AddHandler 增益条.MouseUp, AddressOf 提交增益
        侧栏.Controls.Add(增益条, 0, 6)

        元素电平标签.Dock = DockStyle.Fill
        元素电平标签.Margin = New Padding(0)
        元素电平标签.TextAlign = ContentAlignment.MiddleLeft
        元素电平标签.Text = "元素电平 —"
        元素电平标签.ForeColor = Color.FromArgb(190, 200, 212)
        侧栏.Controls.Add(元素电平标签, 0, 7)

        元素电平条.Dock = DockStyle.Fill
        元素电平条.Margin = New Padding(0)
        元素电平条.Minimum = 0
        元素电平条.Maximum = 1000
        元素电平条.Value = 0
        元素电平条.BackColor = Color.Transparent
        元素电平条.BackColor1 = Color.FromArgb(26, 30, 36)
        元素电平条.TrackColor = Color.FromArgb(32, 38, 46)
        元素电平条.FillColor = Color.FromArgb(120, 235, 240)
        元素电平条.BorderColor = Color.FromArgb(44, 52, 62)
        元素电平条.BorderSize = 1
        元素电平条.BorderRadius = 5
        元素电平条.AnimationDuration = 80
        侧栏.Controls.Add(元素电平条, 0, 8)

        提示标签.Dock = DockStyle.Fill
        提示标签.Margin = New Padding(0)
        提示标签.Padding = New Padding(0, 14, 0, 0)
        提示标签.ForeColor = Color.FromArgb(140, 150, 162)
        提示标签.Text = "IAMF 原生内容可调元素增益与 Solo/Mute；授权模块内容由模块自己渲染，这里只读。"
        侧栏.Controls.Add(提示标签, 0, 9)
    End Sub

    Private Sub 构建底栏()
        Dim 底栏 As New TableLayoutPanel With {.Dock = DockStyle.Bottom, .Height = 112,
            .ColumnCount = 2, .RowCount = 2, .Padding = New Padding(12, 6, 12, 6),
            .BackColor = Color.FromArgb(20, 24, 30), .Margin = New Padding(0)}
        底栏.ColumnStyles.Add(New ColumnStyle(SizeType.Percent, 100.0F))
        底栏.ColumnStyles.Add(New ColumnStyle(SizeType.Absolute, 210.0F))
        底栏.RowStyles.Add(New RowStyle(SizeType.Absolute, 42.0F))
        底栏.RowStyles.Add(New RowStyle(SizeType.Percent, 100.0F))
        Dim 操作 As New FlowLayoutPanel With {.Dock = DockStyle.Fill, .WrapContents = False,
            .Margin = New Padding(0), .FlowDirection = FlowDirection.LeftToRight}
        底栏.Controls.Add(操作, 0, 0)
        配置底栏按钮(底栏DIM, "DIM", 57, 操作, Sub() 底栏操作(声航监听.切换DIM(取底栏当前())))
        配置底栏按钮(底栏CUT, "CUT", 57, 操作, Sub() 底栏操作(声航监听.切换CUT(取底栏当前())))
        配置底栏按钮(底栏Mono, "Mono", 61, 操作, Sub() 底栏操作(声航监听.切换Mono(取底栏当前())))
        配置底栏按钮(底栏旁路, "旁路监听", 90, 操作, Sub() 底栏操作(声航监听.切换旁路(取底栏当前())))
        底栏旁路.ToolTipText = "可逆旁路监听选听与设备处理；保留主音量、主静音、CUT 和输出保护。"
        配置底栏按钮(底栏清独听, "清独听", 77, 操作, AddressOf 底栏清除独听)
        配置底栏按钮(召回参考按钮, "REF", 55, 操作, AddressOf 开始REF)
        召回参考按钮.ToolTipText = "召回当前设备数字参考主音量；300 ms 渐变，每次提升最多 6 dB，保留播放器主静音。"
        配置底栏按钮(保存参考按钮, "存REF", 64, 操作, AddressOf 保存REF)
        保存参考按钮.ToolTipText = "将当前播放器主音量保存为此设备的数字参考值；保存不会改变音量。"
        Dim 说明 As New TableLayoutPanel With {.Dock = DockStyle.Fill, .ColumnCount = 1, .RowCount = 2, .Margin = New Padding(0)}
        说明.RowStyles.Add(New RowStyle(SizeType.Percent, 50.0F))
        说明.RowStyles.Add(New RowStyle(SizeType.Percent, 50.0F))
        For Each 标签 In New Label() {参考标签, 底栏旁路回执}
            标签.Dock = DockStyle.Fill
            标签.Margin = New Padding(0)
            标签.TextAlign = ContentAlignment.MiddleLeft
            标签.ForeColor = Color.FromArgb(160, 176, 193)
            标签.AutoEllipsis = True
            说明.Controls.Add(标签)
        Next
        参考标签.Text = "REF · 此设备尚未保存数字参考值"
        底栏旁路回执.Text = "监听旁路 · —"
        底栏.Controls.Add(说明, 0, 1)
        Dim 右栏 As New TableLayoutPanel With {.Dock = DockStyle.Fill, .ColumnCount = 1, .RowCount = 4, .Margin = New Padding(6, 0, 0, 0)}
        右栏.RowStyles.Add(New RowStyle(SizeType.Absolute, 22.0F))
        右栏.RowStyles.Add(New RowStyle(SizeType.Absolute, 28.0F))
        右栏.RowStyles.Add(New RowStyle(SizeType.Absolute, 24.0F))
        右栏.RowStyles.Add(New RowStyle(SizeType.Percent, 100.0F))
        底栏.Controls.Add(右栏, 1, 0)
        底栏.SetRowSpan(右栏, 2)
        主音量标签.Dock = DockStyle.Fill
        主音量标签.Margin = New Padding(0)
        主音量标签.TextAlign = ContentAlignment.MiddleLeft
        主音量标签.ForeColor = Color.FromArgb(220, 230, 240)
        主音量标签.Text = "播放器主音量 —"
        右栏.Controls.Add(主音量标签, 0, 0)
        主音量条.Dock = DockStyle.Fill
        主音量条.Margin = New Padding(0)
        主音量条.Minimum = 0
        主音量条.Maximum = 100
        主音量条.SmallChange = 1
        主音量条.LargeChange = 5
        主音量条.Enabled = False
        主音量条.TrackThickness = 5
        主音量条.TrackRadius = 3
        主音量条.TrackColor = Color.FromArgb(75, 90, 104)
        主音量条.TrackFillColor = Color.FromArgb(70, 145, 145)
        主音量条.ThumbColor = Color.FromArgb(65, 105, 112)
        主音量条.ThumbBorderWidth = 0
        主音量条.ThumbWidth = 36
        主音量条.ThumbHeight = 24
        主音量条.ThumbTextMode = LakeUI.ExcellentTrackBar.ThumbTextModeEnum.Value
        主音量条.ThumbTextDecimalPlaces = 0
        主音量条.ThumbTextColor = Color.White
        AddHandler 主音量条.MouseDown, Sub(sender, e)
                                          If e.Button = MouseButtons.Left Then
                                              正在拖动主音量 = True
                                              REF计时器.Stop()
                                          End If
                                      End Sub
        AddHandler 主音量条.MouseUp, Sub() 正在拖动主音量 = False
        AddHandler 主音量条.MouseCaptureChanged, Sub()
                                                    If Not 主音量条.Capture Then 正在拖动主音量 = False
                                                End Sub
        AddHandler 主音量条.LostFocus, Sub() 正在拖动主音量 = False
        AddHandler 主音量条.ValueChanged, AddressOf 主音量变化
        右栏.Controls.Add(主音量条, 0, 1)
        输出峰值标签.Dock = DockStyle.Fill
        输出峰值标签.Margin = New Padding(0)
        输出峰值标签.TextAlign = ContentAlignment.MiddleLeft
        输出峰值标签.ForeColor = Color.FromArgb(160, 176, 193)
        输出峰值标签.Text = "输出峰值 — dBFS"
        右栏.Controls.Add(输出峰值标签, 0, 2)
        输出峰值条.Dock = DockStyle.Fill
        输出峰值条.Margin = New Padding(0)
        输出峰值条.Minimum = 0
        输出峰值条.Maximum = 600
        输出峰值条.BackColor = Color.Transparent
        输出峰值条.BackColor1 = Color.FromArgb(30, 36, 44)
        输出峰值条.TrackColor = Color.FromArgb(30, 36, 44)
        输出峰值条.FillColor = Color.FromArgb(120, 235, 220)
        输出峰值条.BorderRadius = 3
        输出峰值条.AnimationDuration = 80
        右栏.Controls.Add(输出峰值条, 0, 3)
        Controls.Add(底栏)
        ' Dock 从后往前布置，固定底栏和状态行必须先于填满页占用空间。
        Controls.SetChildIndex(底栏, 0)
        Controls.SetChildIndex(选项卡, 0)
        刷新底栏()
    End Sub

    Private Shared Sub 配置底栏按钮(项 As LakeUI.ModernButton, 文本 As String, 宽 As Integer, 容器 As Control, 执行 As Action)
        项.Text = 文本
        项.AutoSize = False
        项.Size = New Size(宽, 32)
        项.Margin = New Padding(0, 2, 4, 0)
        项.BackColor = Color.Transparent
        项.BackColor1 = Color.FromArgb(34, 40, 48)
        项.HoverBackColor1 = Color.FromArgb(60, 90, 100)
        项.PressedBackColor1 = Color.FromArgb(25, 104, 100)
        项.BorderRadius = 6
        项.BorderSize = 0
        项.ForeColor = Color.FromArgb(225, 232, 240)
        项.Enabled = False
        AddHandler 项.Click, Sub() 执行()
        容器.Controls.Add(项)
    End Sub

    Private Function 取底栏当前() As IntPtr
        If 取播放器 Is Nothing Then Return IntPtr.Zero
        Dim player = 取播放器()
        Dim s As New 声航监听快照
        If player <> 底栏播放器 OrElse Not 声航监听.读取(player, s) OrElse
            s.generation <> 底栏代次 OrElse s.设备键 <> 底栏设备键 Then Return IntPtr.Zero
        Return player
    End Function

    Private Function 取主音量() As Single
        If 读取主音量 Is Nothing Then Return Single.NaN
        Dim 值 = 读取主音量()
        Return If(Single.IsFinite(值) AndAlso 值 >= 0.0F AndAlso 值 <= 1.0F, 值, Single.NaN)
    End Function

    Private Shared Function 数字音量(值 As Single) As String
        If Not Single.IsFinite(值) Then Return "—"
        Return If(值 = 0, "−∞ dB", $"{20.0F * MathF.Log10(值):0.0} dB")
    End Function

    Private Sub 刷新底栏()
        If IsDisposed OrElse Disposing Then Return
        Dim player = If(取播放器 IsNot Nothing, 取播放器(), IntPtr.Zero)
        Dim s As New 声航监听快照
        Dim 有快照 = 声航监听.读取(player, s)
        If 底栏播放器 <> player OrElse 底栏代次 <> s.generation OrElse 底栏设备键 <> s.设备键 Then
            REF计时器.Stop()
            正在拖动主音量 = False
            底栏区间读取.清除()
        End If
        If Not 有快照 OrElse Not s.可监听 Then 底栏区间读取.清除()
        底栏播放器 = player
        底栏代次 = s.generation
        底栏设备键 = s.设备键
        Dim 可监听 = 有快照 AndAlso s.可监听
        Dim 主音量 = 取主音量()
        主音量条.Enabled = Single.IsFinite(主音量) AndAlso 写入主音量 IsNot Nothing
        主音量标签.Text = If(Single.IsFinite(主音量), $"播放器主音量 {主音量 * 100.0F:0.#}% · {数字音量(主音量)}", "播放器主音量 —")
        If Single.IsFinite(主音量) AndAlso Not 正在拖动主音量 Then
            正在刷新主音量 = True
            Try
                主音量条.Value = 主音量 * 100.0R
            Finally
                正在刷新主音量 = False
            End Try
        End If
        Dim 参考 As Single
        Dim 有参考 = 可监听 AndAlso 声航监听.读取REF(s, 参考)
        保存参考按钮.Enabled = 可监听 AndAlso s.设备键.Length > 0 AndAlso Single.IsFinite(主音量)
        召回参考按钮.Enabled = 有参考 AndAlso 主音量条.Enabled AndAlso Not REF计时器.Enabled
        参考标签.Text = If(有参考, $"REF 数字参考 {数字音量(参考)} · 提升最多 +6 dB / 次", "REF · 此设备尚未保存数字参考值")
        Dim b As New 声航监听旁路状态
        Dim 有旁路 = 可监听 AndAlso 声航监听.读取旁路(player, b) AndAlso b.generation = s.generation
        底栏旁路.Enabled = 有旁路
        底栏旁路.Text = If(有旁路 AndAlso b.bypassed <> 0UI, "恢复监听", "旁路监听")
        底栏旁路.BackColor1 = If(有旁路 AndAlso b.bypassed <> 0UI, Color.FromArgb(25, 104, 100), Color.FromArgb(34, 40, 48))
        If 有旁路 Then
            Dim 实际 = If(b.appliedRequest = 0UI, "本段尚无提交", If(b.effectiveBypassed <> 0UI, "输出已旁路", "输出监听处理"))
            底栏旁路回执.Text = $"旁路 {(If(b.bypassed <> 0UI, "开", "关"))} · {If(b.appliedRequest <> 0UI AndAlso b.appliedRequest = b.requestId, "请求已提交", "待输出")} · {实际}"
        Else
            底栏旁路回执.Text = If(可监听, "当前内核未提供监听旁路", "监听旁路 · —")
        End If
        For Each 项 In New LakeUI.ModernButton() {底栏DIM, 底栏CUT, 底栏Mono, 底栏清独听}
            项.Enabled = 可监听
        Next
        底栏DIM.BackColor1 = If(可监听 AndAlso s.dimDb < 0, Color.FromArgb(25, 104, 100), Color.FromArgb(34, 40, 48))
        底栏CUT.BackColor1 = If(可监听 AndAlso s.cut <> 0UI, Color.FromArgb(170, 59, 55), Color.FromArgb(34, 40, 48))
        底栏Mono.BackColor1 = If(可监听 AndAlso s.mode = 6UI, Color.FromArgb(25, 104, 100), Color.FromArgb(34, 40, 48))
        Dim 区间 As New 声航监听快照
        Dim 标志 As 声航区间标志 = 声航区间标志.无新增
        Dim 已读区间 = 可监听 AndAlso Visible AndAlso IsHandleCreated AndAlso 底栏区间读取.读取(player, s.generation, 区间, 标志)
        Dim 有峰 = 已读区间 AndAlso 声航监听.有区间峰(区间, 标志)
        Dim 峰 = -120.0F
        If 有峰 Then
            For i = 0 To Math.Min(CInt(区间.channels), 区间.peak.Length) - 1
                If Single.IsFinite(区间.peak(i)) Then 峰 = Math.Max(峰, 线性转Db(区间.peak(i)))
            Next
        End If
        Dim 说明 = If(已读区间, 声航监听.区间说明(标志),
            If(可监听, If(声航监听.支持区间, "区间读取暂不可用", "当前内核未提供区间峰值"), ""))
        输出峰值标签.Text = If(有峰, $"输出峰值 {If(峰 <= -120, "−∞", 峰.ToString("0.0"))} dBFS", "输出峰值 — dBFS") &
            If(说明 = "", "", " · " & 说明)
        输出峰值标签.ForeColor = If((标志 And 声航区间标志.缺口) <> 0, Color.SandyBrown, Color.FromArgb(205, 216, 229))
        输出峰值条.Value = CInt(Math.Clamp(峰 + 60.0F, 0.0F, 60.0F) * 10.0F)
        输出峰值条.FillColor = If(峰 >= 0, Color.Salmon, If(峰 >= -6, Color.SandyBrown, Color.FromArgb(120, 235, 220)))
    End Sub

    Private Sub 底栏操作(成功 As Boolean)
        报告操作(If(成功, "监听操作已接受，等待输出回执。", "监听操作未接受，请检查当前会话。"))
        刷新底栏()
    End Sub

    Private Sub 底栏清除独听()
        Dim player = 取底栏当前()
        Dim PCM成功 = 声航监听.清除独听(player)
        Dim 元素成功 = 渲染 Is Nothing OrElse 渲染.清除元素独奏 Is Nothing OrElse 渲染.清除元素独奏()
        If 元素成功 Then 本窗独奏.Clear()
        底栏操作(PCM成功 AndAlso 元素成功)
    End Sub

    Private Sub 主音量变化(sender As Object, e As EventArgs)
        If 正在刷新主音量 OrElse 写入主音量 Is Nothing Then Return
        REF计时器.Stop()
        Dim 值 = CSng(主音量条.Value / 100.0R)
        If Not 写入主音量(值) Then 报告操作("主音量写入失败，请检查当前播放会话。")
        刷新底栏()
    End Sub

    Private Sub 保存REF()
        REF计时器.Stop()
        Dim player = 取底栏当前()
        Dim 主音量 = 取主音量()
        Dim 成功 = 声航监听.保存REF(player, 底栏代次, 主音量)
        报告操作(If(成功, $"已为当前设备保存数字 REF {数字音量(主音量)}。", "REF 未保存：当前设备无效或配置写入失败。"))
        刷新底栏()
    End Sub

    Private Sub 开始REF()
        REF计时器.Stop()
        Dim player = 取底栏当前()
        Dim s As New 声航监听快照
        Dim 参考 As Single
        Dim 当前 = 取主音量()
        If 写入主音量 Is Nothing OrElse Not 声航监听.读取(player, s) OrElse Not 声航监听.读取REF(s, 参考) Then
            报告操作("此设备尚无可召回的数字 REF。")
            Return
        End If
        Dim 目标 = 声航监听.REF召回目标(当前, 参考)
        If Not Single.IsFinite(目标) Then Return
        If Math.Abs(目标 - 当前) < 0.000001F Then
            报告操作("播放器主音量已在此设备的数字 REF。")
            Return
        End If
        REF播放器 = player
        REF代次 = s.generation
        REF设备键 = s.设备键
        REF起点 = 当前
        REF终点 = 目标
        REF原参考 = 参考
        REF上次写入 = 当前
        REF开始时间 = Environment.TickCount64
        REF计时器.Start()
        刷新底栏()
    End Sub

    Private Sub 推进REF()
        Dim s As New 声航监听快照
        Dim 当前 = 取主音量()
        Dim player = If(取播放器 IsNot Nothing, 取播放器(), IntPtr.Zero)
        If Not Visible OrElse Disposing OrElse IsDisposed OrElse player <> REF播放器 OrElse
            Not 声航监听.读取(player, s) OrElse Not s.可监听 OrElse s.generation <> REF代次 OrElse
            s.设备键 <> REF设备键 OrElse Not Single.IsFinite(当前) OrElse Math.Abs(当前 - REF上次写入) > 0.00001F Then
            REF计时器.Stop()
            Return
        End If
        Dim 比例 = Math.Clamp(CDbl(Environment.TickCount64 - REF开始时间) / 300.0R, 0.0R, 1.0R)
        Dim 值 = CSng(REF起点 + (REF终点 - REF起点) * 比例)
        If 写入主音量 Is Nothing OrElse Not 写入主音量(值) Then
            REF计时器.Stop()
            报告操作("REF 渐变中止：主音量写入失败。")
            Return
        End If
        REF上次写入 = 值
        If 比例 >= 1.0R Then
            REF计时器.Stop()
            报告操作(If(REF终点 < REF原参考, $"REF 已提升至 {数字音量(REF终点)}；本次达到提升上限，可再次召回。", $"已召回数字 REF {数字音量(REF终点)}。"))
            刷新底栏()
        End If
    End Sub

    Private Sub 配置监听开关(开关 As LakeUI.ModernCheckBox, 文本 As String)
        开关.AutoSize = True
        开关.BackColor = Color.Transparent
        开关.BoxBorderRadius = 5
        开关.BoxBorderSize = 0
        开关.BoxCheckedBackColor = Color.OliveDrab
        开关.BoxUncheckedBackColor = Color.FromArgb(60, 220, 220, 220)
        开关.BoxInnerPadding = 4
        开关.BoxSize = 20
        开关.BoxTextSpacing = 8
        开关.ClickAnywhere = True
        开关.ForeColor = Color.FromArgb(210, 220, 230)
        开关.Font = New Font("Microsoft YaHei UI", 9.0F)
        开关.Text = 文本
        开关.Margin = New Padding(0, 2, 18, 0)
        开关.Enabled = False
        AddHandler 开关.CheckedChanged, AddressOf 监听变化
    End Sub

    ''' <summary>渲染页只读回读：读写都走同一套可选导出，旧内核时整页禁用。</summary>
    Friend Sub 刷新渲染()
        If IsDisposed OrElse Disposing Then Return
        If 渲染 Is Nothing Then
            渲染页控件.同步能力(Nothing)
            Return
        End If
        Dim 能力 As 声航渲染能力 = Nothing
        If 渲染.读取能力 IsNot Nothing Then 能力 = 渲染.读取能力()
        Dim 配置 As 声航渲染配置 = Nothing
        If 渲染.读取配置 IsNot Nothing Then 配置 = 渲染.读取配置()
        If 配置 Is Nothing Then
            渲染页控件.同步能力(能力)
        Else
            渲染页控件.同步(配置, 能力)
        End If
        Dim 电平 As 声航渲染电平 = Nothing
        If 渲染.读取电平 IsNot Nothing Then 电平 = 渲染.读取电平()
        渲染页控件.同步电平(电平)
        Dim Iamf As 声航Iamf信息 = Nothing
        If 渲染.读取Iamf IsNot Nothing Then Iamf = 渲染.读取Iamf()
        渲染页控件.同步Iamf(Iamf)
        Dim 呈现列表 As IReadOnlyList(Of 声航Iamf呈现) = Nothing
        If 渲染.读取Iamf呈现 IsNot Nothing Then 呈现列表 = 渲染.读取Iamf呈现()
        渲染页控件.同步Iamf呈现(呈现列表)
        If 待确认呈现.HasValue Then
            Dim 目标 = 待确认呈现.Value
            If Iamf IsNot Nothing AndAlso Iamf.可用 AndAlso Iamf.激活 AndAlso Iamf.呈现Id = 目标 Then
                待确认呈现 = Nothing
                报告操作($"IAMF 呈现 {目标} 已由当前流确认。")
            ElseIf Environment.TickCount64 >= 呈现期限 Then
                待确认呈现 = Nothing
                报告操作($"IAMF 呈现 {目标} 尚未确认，请检查播放状态。")
            End If
        End If
        Dim 校准列表 As IReadOnlyList(Of 声航扬声器校准) = Nothing
        If 渲染.读取扬声器校准 IsNot Nothing Then 校准列表 = 渲染.读取扬声器校准()
        渲染页控件.同步扬声器校准(校准列表)
        Dim 响度 As 声航响度电平 = Nothing
        If 渲染.读取响度 IsNot Nothing Then 响度 = 渲染.读取响度()
        渲染页控件.同步响度(响度)
    End Sub

    Friend Sub 报告操作(消息 As String)
        操作显示至 = Environment.TickCount64 + 6000
        状态标签.Text = 消息
    End Sub

    Private Sub 提交Iamf归一化(目标Lkfs As Single)
        Dim 成功 = 渲染 IsNot Nothing AndAlso 渲染.设置Iamf归一化 IsNot Nothing AndAlso 渲染.设置Iamf归一化(目标Lkfs)
        报告操作(If(成功, "IAMF 归一化请求已提交。", "IAMF 归一化写入失败。"))
        If Not 成功 Then 刷新渲染()
    End Sub

    Private Sub 提交Iamf呈现(标识 As UInteger)
        待确认呈现 = Nothing
        If 渲染 Is Nothing OrElse 渲染.选择Iamf呈现 Is Nothing OrElse Not 渲染.选择Iamf呈现(标识) Then
            报告操作("IAMF 呈现切换失败：当前流未声明该呈现或会话拒绝。")
            刷新渲染()
            Return
        End If
        待确认呈现 = 标识
        呈现期限 = Environment.TickCount64 + 5000
        报告操作($"IAMF 呈现 {标识} 已请求，等待流确认。")
    End Sub

    Private Sub 提交扬声器校准(校准 As 声航扬声器校准)
        Dim 成功 = 渲染 IsNot Nothing AndAlso 渲染.写入扬声器校准 IsNot Nothing AndAlso 渲染.写入扬声器校准(校准)
        If 成功 Then 渲染页控件.移除草稿(校准.标识)
        报告操作(If(成功, $"扬声器 {校准.标识} 校准已提交。", "校准写入失败，保留草稿。"))
    End Sub

    Private Sub 重置扬声器校准()
        Dim 成功 = 渲染 IsNot Nothing AndAlso 渲染.重置扬声器校准 IsNot Nothing AndAlso 渲染.重置扬声器校准()
        If 成功 Then 渲染页控件.移除草稿()
        报告操作(If(成功, "全部校准重置请求已提交。", "校准重置失败，保留草稿。"))
    End Sub

    Friend Function 停止测试() As Boolean
        Return 渲染页控件.停止测试()
    End Function

    Private Sub 撤销活动测试()
        If Not 渲染页控件.IsDisposed AndAlso 渲染页控件.需停止测试 Then 停止测试()
    End Sub

    Private Sub 退出监听()
        REF计时器.Stop()
        底栏区间读取.清除()
        监听页控件?.结束临时独听()
        撤销活动测试()
        If 已退出监听 Then Return
        已退出监听 = True
        If Not 清除元素试听() Then 报告操作("清除元素试听失败，请在播放器中重试。")
    End Sub

    Friend Function 元素试听摘要() As String
        Dim 项 As New List(Of String)()
        If 本窗独奏.Count > 0 Then 项.Add($"独听 {本窗独奏.Count}")
        If 本窗静音.Count > 0 Then 项.Add($"静音 {本窗静音.Count}")
        Return String.Join(" · ", 项)
    End Function

    Friend Function 清除元素试听() As Boolean
        If 渲染 Is Nothing Then Return True
        For Each 标识 In 本窗独奏.ToArray()
            If 渲染.设置元素独奏 IsNot Nothing AndAlso 渲染.设置元素独奏(标识, False) Then 本窗独奏.Remove(标识)
        Next
        For Each 标识 In 本窗静音.ToArray()
            If 渲染.设置元素静音 IsNot Nothing AndAlso 渲染.设置元素静音(标识, False) Then 本窗静音.Remove(标识)
        Next
        Return 本窗独奏.Count = 0 AndAlso 本窗静音.Count = 0
    End Function

    Friend Sub 会话已更换()
        REF计时器.Stop()
        底栏区间读取.清除()
        正在拖动主音量 = False
        底栏播放器 = IntPtr.Zero
        底栏代次 = 0UI
        底栏设备键 = String.Empty
        监听页控件?.会话已更换()
        本窗独奏.Clear()
        本窗静音.Clear()
        待确认呈现 = Nothing
        渲染页控件.移除草稿()
        设备页控件?.会话已更换()
        ' 此回调可能由取页面指针发出，交由下一次 UI Tick 刷新，避免重入句柄提供器。
    End Sub

    Private Sub 提交扬声器测试(标识 As UInteger, 模式 As UInteger,
        电平Db As Single, 启用 As Boolean)
        Dim 成功 = 渲染 IsNot Nothing AndAlso 渲染.扬声器测试 IsNot Nothing AndAlso
            渲染.扬声器测试(标识, 模式, 电平Db, 启用)
        If 启用 AndAlso Not 成功 Then
            ' 旧内核可能已缓存测试状态，再报告入队失败；显式清除，保留停止失败警告。
            If 停止测试() Then 报告操作("测试启动失败，已请求撤销。")
            Return
        End If
        渲染页控件.测试回执(启用, 成功)
        If 启用 Then
            If 渲染页控件.需停止测试 Then 报告操作($"扬声器 {标识} 测试已请求，松开停止。")
        Else
            报告操作(If(成功, "停止测试请求已提交。", "停止测试失败！请降低硬件音量并重试。"))
        End If
    End Sub

    Private Sub 提交渲染配置(配置 As 声航渲染配置)
        Dim 成功 = 渲染 IsNot Nothing AndAlso 渲染.写入配置 IsNot Nothing AndAlso 渲染.写入配置(配置)
        渲染页控件.配置写入回执(成功)
        报告操作(If(成功, "渲染参数已提交。", "渲染参数写入失败：当前会话拒绝或内核不支持。"))
    End Sub

    Private Sub 重置渲染电平()
        Dim 成功 = 渲染 IsNot Nothing AndAlso 渲染.重置电平 IsNot Nothing AndAlso 渲染.重置电平()
        If 成功 Then 渲染页控件.清零电平()
        报告操作(If(成功, "电平重置请求已提交。", "电平重置失败。"))
        刷新渲染()
    End Sub

    Private Sub 重置渲染响度()
        Dim 成功 = 渲染 IsNot Nothing AndAlso 渲染.重置响度 IsNot Nothing AndAlso 渲染.重置响度()
        报告操作(If(成功, "响度积分清零请求已提交。", "响度积分清零失败。"))
        刷新渲染()
    End Sub

    Friend Sub 显示(owner As Form)
        If owner IsNot Nothing Then Owner = owner
        If Not Visible Then Show() Else Activate()
        BringToFront()
        刷新场景()
    End Sub

    Friend Sub 刷新场景()
        If IsDisposed OrElse Disposing Then Return
        刷新渲染()
        设备页控件?.刷新()
        ' A 300 ms refresh must not yank the thumb out from under the user.
        If 正在拖动增益 Then Return
        Dim 场景 = 读取场景()
        当前场景 = 场景
        当前元素电平列表 = Nothing
        If 渲染 IsNot Nothing AndAlso 渲染.读取元素电平 IsNot Nothing Then
            当前元素电平列表 = 渲染.读取元素电平()
        End If
        渲染页控件.同步场景(场景)
        舞台.场景 = 场景
        舞台.Invalidate()
        正在刷新 = True
        Try
            Dim 保留 = 0
            Dim 有独奏 = 当前元素电平列表 IsNot Nothing AndAlso 当前元素电平列表.Any(Function(项) 项.独奏)
            Dim 名称列表 As New List(Of String)
            If 场景 IsNot Nothing Then
                For Each 源 In 场景.源列表
                    If 当前元素 IsNot Nothing AndAlso 当前元素.标识 = 源.标识 Then 保留 = 名称列表.Count
                    Dim 电平 = 查找元素电平(源.标识)
                    Dim 标记 = String.Empty
                    If 电平 IsNot Nothing Then
                        If 电平.独奏 Then 标记 &= " · S"
                        If 电平.静音 Then
                            标记 &= " · 主动静音"
                        ElseIf Not 电平.独奏 AndAlso 有独奏 Then
                            标记 &= " · 独听排除"
                        End If
                    End If
                    名称列表.Add(源.简短名称 & 标记)
                Next
            End If
            元素列表.Items.Clear()
            元素列表.Items.AddRange(名称列表)
            If 元素列表.Items.Count > 0 Then
                元素列表.SelectedIndex = Math.Clamp(保留, 0, 元素列表.Items.Count - 1)
            End If
        Finally
            正在刷新 = False
        End Try
        If 元素列表.Items.Count > 0 Then
            选择变化(Nothing, EventArgs.Empty)
        Else
            当前元素 = Nothing
            当前元素电平 = Nothing
        End If
        同步监听状态()

        If 场景 Is Nothing Then
            路由标签.Text = "场景不可用"
            If Environment.TickCount64 >= 操作显示至 Then 状态标签.Text = 无场景说明()
            增益条.Enabled = False
            更新增益控件()
            Return
        End If

        Select Case 场景.路由
            Case 声航路由.内核原生
                路由标签.Text = "内核原生 · IAMF/多声道"
            Case 声航路由.模块授权
                路由标签.Text = "授权模块 · 只读摘要"
            Case 声航路由.模块直通
                路由标签.Text = "授权模块 · 直通"
            Case Else
                路由标签.Text = "锁定 · 需要授权模块"
        End Select
        If Environment.TickCount64 >= 操作显示至 Then 状态标签.Text = $"场景源 {场景.源列表.Count} · 头部追踪 {(If(场景.头部追踪, "开", "关"))}"
        更新增益控件()
    End Sub

    Private Function 无场景说明() As String
        If 取播放器 Is Nothing Then Return "当前内核未提供空间场景，或没有活动会话。"
        Dim player = 取播放器()
        If player = IntPtr.Zero Then Return "未打开媒体 · 可在节目检查页选择本地文件。"
        Dim s As New 声航监听快照
        If Not 声航监听.读取(player, s) Then Return "当前内核不支持监听，请更新内核；仍可查看可用的渲染设置。"
        If s.route = 0UI Then Return "暂无音频输出 · 请打开媒体并选择音轨，或在节目检查页选择本地文件。"
        If s.route = 2UI Then Return "编码直通 · 请先在播放器改为解码输出，才能使用 PCM 监听。"
        If Not s.可监听 Then Return s.摘要 & " · 请选择可解码音轨并连接音频设备。"
        Return $"{s.channels} 声道 PCM · {If(s.running <> 0UI, s.摘要, "暂停或等待输出")} · 当前没有空间对象。"
    End Function

    Private Sub 选择变化(sender As Object, e As EventArgs)
        If 正在刷新 Then Return
        当前元素 = Nothing
        当前元素电平 = Nothing
        If 当前场景 Is Nothing Then Return
        Dim 索引 = 元素列表.SelectedIndex
        If 索引 < 0 OrElse 索引 >= 当前场景.源列表.Count Then Return
        当前元素 = 当前场景.源列表(索引)
        当前元素电平 = 查找元素电平(当前元素.标识)
        增益条.Value = Math.Clamp(CDbl(当前元素.增益Db), 增益条.Minimum, 增益条.Maximum)
        更新增益控件()
        同步监听状态()
    End Sub

    Private Sub 更新增益控件()
        Dim 可编辑 = 当前场景 IsNot Nothing AndAlso 当前场景.可编辑IAMF增益 AndAlso 当前元素 IsNot Nothing
        Dim 可监听 = 可编辑 AndAlso 渲染 IsNot Nothing
        增益条.Enabled = 可编辑
        独奏开关.Enabled = 可监听 AndAlso 渲染.设置元素独奏 IsNot Nothing
        静音开关.Enabled = 可监听 AndAlso 渲染.设置元素静音 IsNot Nothing
        增益标签.Text = If(当前元素 Is Nothing,
            "元素增益 —",
            $"元素增益 {增益条.Value:0.0} dB")
        提示标签.Text = If(可编辑,
            "Solo 后只有独奏元素进总线；Mute 始终优先。电平在推子后、求和前测量。",
            If(当前场景 IsNot Nothing AndAlso 当前场景.路由 = 声航路由.模块授权,
               "模块自己渲染和定位；宿主不二次空间化，也不伪造对象坐标。",
               "当前内容没有可调 IAMF 元素；舞台只显示内核/模块报告的事实。"))
    End Sub

    Private Sub 监听变化(sender As Object, e As EventArgs)
        If 正在刷新监听 OrElse 当前元素 Is Nothing OrElse 当前场景 Is Nothing Then Return
        If Not 当前场景.可编辑IAMF增益 OrElse 渲染 Is Nothing Then Return
        Dim 成功 As Boolean
        If sender Is 静音开关 Then
            成功 = 渲染.设置元素静音 IsNot Nothing AndAlso 渲染.设置元素静音(当前元素.标识, 静音开关.Checked)
            If 成功 Then
                If 静音开关.Checked Then 本窗静音.Add(当前元素.标识) Else 本窗静音.Remove(当前元素.标识)
            End If
        ElseIf sender Is 独奏开关 Then
            成功 = 渲染.设置元素独奏 IsNot Nothing AndAlso 渲染.设置元素独奏(当前元素.标识, 独奏开关.Checked)
            If 成功 Then
                If 独奏开关.Checked Then 本窗独奏.Add(当前元素.标识) Else 本窗独奏.Remove(当前元素.标识)
            End If
        Else
            Return
        End If
        If Not 成功 Then
            同步监听状态()
            报告操作("元素监听写入失败：当前会话拒绝或内核不支持。")
        Else
            报告操作($"元素 {当前元素.标识}：{If(sender Is 静音开关, "静音", "独听")}请求已提交。")
        End If
    End Sub

    Private Sub 同步监听状态()
        If 当前元素 Is Nothing Then
            正在刷新监听 = True
            Try
                独奏开关.Checked = False
                静音开关.Checked = False
            Finally
                正在刷新监听 = False
            End Try
            元素电平标签.Text = "元素电平 —"
            元素电平条.Value = 0
            Return
        End If
        当前元素电平 = 查找元素电平(当前元素.标识)
        Dim 有状态 = 当前元素电平 IsNot Nothing
        正在刷新监听 = True
        Try
            独奏开关.Checked = 有状态 AndAlso 当前元素电平.独奏
            静音开关.Checked = 有状态 AndAlso 当前元素电平.静音
        Finally
            正在刷新监听 = False
        End Try
        If 当前元素电平 Is Nothing Then
            元素电平标签.Text = "元素电平 —（等待下一帧）"
            元素电平条.Value = 0
            Return
        End If
        Dim 峰值Db = 线性转Db(当前元素电平.峰值)
        Dim RmsDb = 线性转Db(当前元素电平.Rms)
        当前元素响度 = Nothing
        If 渲染 IsNot Nothing AndAlso 渲染.读取元素响度 IsNot Nothing Then
            当前元素响度 = 渲染.读取元素响度(当前元素.标识)
        End If
        Dim 响度文本 = String.Empty
        If 当前元素响度 IsNot Nothing AndAlso 当前元素响度.有效 Then
            响度文本 = $" · M {当前元素响度.瞬时Lufs:0.0} / I {当前元素响度.综合Lufs:0.0} LUFS" &
                $" · TP {当前元素响度.真峰值Dbtp:0.0}"
        End If
        元素电平标签.Text = $"峰 {峰值Db:0.0} · RMS {RmsDb:0.0} dBFS{响度文本}"
        元素电平条.Value = Math.Clamp(CInt((峰值Db + 60.0F) / 60.0F * 1000.0F), 0, 1000)
    End Sub

    Private Function 查找元素电平(标识 As UInteger) As 声航元素电平
        If 当前元素电平列表 Is Nothing Then Return Nothing
        For Each 电平 In 当前元素电平列表
            If 电平.标识 = 标识 Then Return 电平
        Next
        Return Nothing
    End Function

    Private Shared Function 线性转Db(值 As Single) As Single
        If 值 <= 0.00001F Then Return -120.0F
        Return CSng(20.0 * Math.Log10(值))
    End Function

    Private Sub 增益变化(sender As Object, e As EventArgs)
        增益标签.Text = $"元素增益 {增益条.Value:0.0} dB"
    End Sub

    Friend Sub 提交增益(sender As Object, e As EventArgs)
        正在拖动增益 = False
        If 当前元素 Is Nothing OrElse 当前场景 Is Nothing OrElse Not 当前场景.可编辑IAMF增益 Then Return
        应用增益(当前元素.标识, CSng(增益条.Value))
    End Sub

    Private 已释放计时器 As Boolean
    Private 已应用DPI缩放 As Boolean
    Private Shared 动画计时器已修正 As Boolean

    ''' <summary>
    ''' LakeUI 的帧调度计时器默认同步派发；控件 Dispose 时 Stop 会与阻塞中的
    ''' Invoke 互等。窗体关闭前把它切成非阻塞派发，避免关闭死锁。
    ''' </summary>
    Private Shared Sub 修正动画计时器()
        If 动画计时器已修正 Then Return
        Try
            Dim 助手类型 = GetType(LakeUI.ModernCheckBox).Assembly.GetType("LakeUI.D3D_AnimationHelper")
            Dim 调度字段 = 助手类型.GetField("_threadScheduler",
                Reflection.BindingFlags.NonPublic Or Reflection.BindingFlags.Static)
            Dim 调度 = If(调度字段 Is Nothing, Nothing, 调度字段.GetValue(Nothing))
            If 调度 Is Nothing Then Return
            Dim 计时字段 = 调度.GetType().GetField("_timer",
                Reflection.BindingFlags.NonPublic Or Reflection.BindingFlags.Instance)
            Dim 计时器 = If(计时字段 Is Nothing, Nothing,
                DirectCast(计时字段.GetValue(调度), LakeUI.PrecisionTimer))
            If 计时器 Is Nothing Then Return
            计时器.DispatchMode = LakeUI.PrecisionTimer.DispatchModeEnum.NonBlocking
            动画计时器已修正 = True
        Catch
            ' LakeUI 内部结构变化时退回默认行为，不影响窗体本身。
        End Try
    End Sub

    Protected Overrides Sub OnLoad(e As EventArgs)
        MyBase.OnLoad(e)
        ' 代码建窗不会带设计器里的 96 DPI 基准；补一次，避免 150% 下固定布局被压扁。
        If Not 已应用DPI缩放 Then
            已应用DPI缩放 = True
            AutoScaleDimensions = New SizeF(96.0F, 96.0F)
            PerformAutoScale()
        End If
    End Sub

    Protected Overrides Sub Dispose(disposing As Boolean)
        If disposing AndAlso Not 已释放计时器 Then
            ' 无消息循环的宿主（离屏测试）可能没有 Current 上下文；LakeUI 会据此
            ' 选择同步 Join，从而与动画线程的 Invoke 互相等待。
            If Not (TypeOf Global.System.Threading.SynchronizationContext.Current Is
                    Global.System.Windows.Forms.WindowsFormsSynchronizationContext) Then
                Global.System.Threading.SynchronizationContext.SetSynchronizationContext(
                    New Global.System.Windows.Forms.WindowsFormsSynchronizationContext())
            End If
            已释放计时器 = True
            退出监听()
            刷新计时器.Stop()
            刷新计时器.Dispose()
            底栏计时器.Stop()
            底栏计时器.Dispose()
            REF计时器.Dispose()
            ' LakeUI 动画线程可能正阻塞在 Invoke；先泵一次消息，避免 Join 等待自己。
            If IsHandleCreated AndAlso Not IsDisposed Then Application.DoEvents()
            ' LakeUI 标签页在窗体隐藏时会重新显示绑定控件，先解绑避免碰到已释放的页。
            If Not 选项卡.IsDisposed Then
                Dim 页面集合 As New List(Of Control)()
                For Each 项 In 选项卡.Items
                    If 项.BoundControl IsNot Nothing Then 页面集合.Add(项.BoundControl)
                    项.BoundControl = Nothing
                Next
                For Each 页面 In 页面集合
                    If Not 页面.IsDisposed Then 页面.Dispose()
                Next
            End If
        End If
        MyBase.Dispose(disposing)
    End Sub
End Class

''' <summary>极坐标舞台：只画报告过的方位；没有坐标的源放在外圈并标记“未定位”。</summary>
Friend NotInheritable Class 声航舞台控件
    Inherits Control

    Private ReadOnly 轴字体 As New Font("Microsoft YaHei UI", 8.0F)
    Private ReadOnly 源字体 As New Font("Microsoft YaHei UI", 8.0F)
    Private ReadOnly 未定位字体 As New Font("Microsoft YaHei UI", 7.0F)
    Private ReadOnly 空场景字体 As New Font("Microsoft YaHei UI", 13.0F)

    <DesignerSerializationVisibility(DesignerSerializationVisibility.Hidden)>
    Friend Property 场景 As 声航场景

    Friend Sub New()
        DoubleBuffered = True
        BackColor = Color.FromArgb(12, 15, 20)
        SetStyle(ControlStyles.ResizeRedraw Or ControlStyles.OptimizedDoubleBuffer Or
                 ControlStyles.AllPaintingInWmPaint Or ControlStyles.UserPaint, True)
    End Sub

    Protected Overrides Sub OnPaint(e As PaintEventArgs)
        MyBase.OnPaint(e)
        Dim g = e.Graphics
        g.SmoothingMode = SmoothingMode.AntiAlias
        g.TextRenderingHint = Drawing.Text.TextRenderingHint.ClearTypeGridFit
        g.Clear(BackColor)

        Dim 中心 As New PointF(ClientSize.Width * 0.48F, ClientSize.Height * 0.5F)
        Dim 半径 = Math.Max(80.0F, Math.Min(ClientSize.Width * 0.42F, ClientSize.Height * 0.42F))
        Using 网格笔 As New Pen(Color.FromArgb(48, 90, 160), 1.0F)
            For Each 比例 In {0.33F, 0.66F, 1.0F}
                g.DrawEllipse(网格笔, 中心.X - 半径 * 比例, 中心.Y - 半径 * 比例,
                    半径 * 比例 * 2, 半径 * 比例 * 2)
            Next
            g.DrawLine(网格笔, 中心.X - 半径, 中心.Y, 中心.X + 半径, 中心.Y)
            g.DrawLine(网格笔, 中心.X, 中心.Y - 半径, 中心.X, 中心.Y + 半径)
        End Using

        Using 轴笔 As New Pen(Color.FromArgb(70, 130, 210), 1.0F)
            g.DrawLine(轴笔, 中心.X, 中心.Y, 中心.X, 中心.Y - 半径)
            g.DrawString("前", 轴字体, Brushes.SlateGray,
                中心.X + 6, 中心.Y - 半径 - 2)
            g.DrawString("L", 轴字体, Brushes.SlateGray,
                中心.X - 半径 - 14, 中心.Y - 6)
            g.DrawString("R", 轴字体, Brushes.SlateGray,
                中心.X + 半径 + 4, 中心.Y - 6)
        End Using

        ' 听者
        Using 听者刷 As New SolidBrush(Color.FromArgb(120, 235, 240))
            g.FillEllipse(听者刷, 中心.X - 5, 中心.Y - 5, 10, 10)
        End Using

        If 场景 Is Nothing OrElse 场景.源列表.Count = 0 Then
            Dim 文案 = If(场景 IsNot Nothing AndAlso 场景.路由 = 声航路由.锁定,
                "需要授权模块", "无可用空间源")
            Dim 大小 = g.MeasureString(文案, 空场景字体)
            g.DrawString(文案, 空场景字体, Brushes.SlateGray,
                中心.X - 大小.Width / 2, 中心.Y + 42)
            Return
        End If

        Dim 无坐标计数 As Integer = 0
        For Each 源 In 场景.源列表
            Dim 有坐标 = 源.极坐标 OrElse Math.Abs(源.位置X) + Math.Abs(源.位置Y) + Math.Abs(源.位置Z) > 0.0001F
            Dim x, y As Single
            If 有坐标 Then
                Dim 方位, 仰角 As Single
                If 源.极坐标 Then
                    方位 = 源.方位角 : 仰角 = 源.仰角
                Else
                    方位 = CSng(Math.Atan2(源.位置X, 源.位置Z) * 180.0 / Math.PI)
                    仰角 = CSng(Math.Asin(Math.Clamp(源.位置Y, -1.0F, 1.0F)) * 180.0 / Math.PI)
                End If
                Dim 距离 = Math.Min(1.0F, Math.Abs(仰角) / 90.0F)
                Dim 水平 = CSng(Math.Cos(仰角 * Math.PI / 180.0)) * (1.0F - 0.15F * 距离)
                x = 中心.X + CSng(Math.Sin(方位 * Math.PI / 180.0)) * 半径 * 水平
                y = 中心.Y - CSng(Math.Sin(仰角 * Math.PI / 180.0)) * 半径
            Else
                无坐标计数 += 1
                Dim 角度 = -90.0 + 无坐标计数 * 28.0
                x = 中心.X + CSng(Math.Cos(角度 * Math.PI / 180.0)) * 半径 * 0.92F
                y = 中心.Y + CSng(Math.Sin(角度 * Math.PI / 180.0)) * 半径 * 0.92F
            End If

            Dim 颜色 = 源类型颜色(源.类型)
            Using 线笔 As New Pen(Color.FromArgb(90, 颜色), 1.0F)
                g.DrawLine(线笔, 中心, New PointF(x, y))
            End Using
            Using 刷 As New SolidBrush(颜色)
                g.FillEllipse(刷, x - 5, y - 5, 10, 10)
            End Using
            g.DrawString(源.简短名称, 源字体, Brushes.Gainsboro,
                x + 8, y - 7)
            If Not 有坐标 Then
                g.DrawString("未定位", 未定位字体, Brushes.SlateGray,
                    x + 8, y + 6)
            End If
        Next
    End Sub

    Private Shared Function 源类型颜色(类型 As 声航源类型) As Color
        Select Case 类型
            Case 声航源类型.对象 : Return Color.FromArgb(255, 120, 120)
            Case 声航源类型.声床 : Return Color.FromArgb(120, 210, 170)
            Case 声航源类型.HOA : Return Color.FromArgb(255, 200, 100)
            Case Else : Return Color.FromArgb(150, 160, 220)
        End Select
    End Function

    Private 已释放字体 As Boolean
    Protected Overrides Sub Dispose(disposing As Boolean)
        If disposing AndAlso Not 已释放字体 Then
            已释放字体 = True
            轴字体.Dispose()
            源字体.Dispose()
            未定位字体.Dispose()
            空场景字体.Dispose()
        End If
        MyBase.Dispose(disposing)
    End Sub
End Class
