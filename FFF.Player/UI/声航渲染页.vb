Imports System.ComponentModel
Imports System.IO
Imports System.Text
Imports System.Text.Json

''' <summary>渲染页配置文件：渲染参数 + 逐扬声器校准。旧版只有渲染字段也能导入。</summary>
Friend NotInheritable Class 声航配置文件
    Public 渲染 As 声航渲染配置
    Public 扬声器 As List(Of 声航扬声器校准)
End Class

''' <summary>声航“渲染”页：监听输出、声床/HOA/对象策略、低音、限幅、HRTF 与真实电平。
''' 控件全部沿用设置页同款 LakeUI 控件；只呈现能力位允许的项。
''' 写入走 SetSpatialRenderConfig，回读与电平由窗口刷新计时器同步。</summary>
Friend NotInheritable Class 声航渲染页
    Inherits LakeUI.ModernPanel

    Friend Event 操作反馈(消息 As String)
    Friend Event 配置提交(配置 As 声航渲染配置)
    Friend Event 电平重置请求()
    ''' <summary>清零 BS.1770 积分、LRA 与真峰值保持。</summary>
    Friend Event 响度重置请求()
    ''' <summary>切换 IAMF 声明响度归一化目标；0 表示关闭。</summary>
    Friend Event Iamf归一化请求(目标Lkfs As Single)
    ''' <summary>切换 IAMF Mix Presentation；标识来自流内声明。</summary>
    Friend Event Iamf呈现请求(标识 As UInteger)
    ''' <summary>逐扬声器校准；用户点“应用”后才提交。</summary>
    Friend Event 扬声器校准请求(校准 As 声航扬声器校准)
    Friend Event 扬声器校准重置请求()
    Friend Event 扬声器测试请求(标识 As UInteger, 模式 As UInteger, 电平Db As Single, 启用 As Boolean)

    Private Const 边距 As Integer = 24
    Private Const 卡片间距 As Integer = 12
    Private Const 滑条行高 As Integer = 44
    Private Const 下拉行高 As Integer = 40
    Private Const 电平行高 As Integer = 40

    Private Enum 项类型
        滑条
        下拉
        开关
        电平
        文本
        按钮
    End Enum

    Private NotInheritable Class 卡片项
        Public ReadOnly 名称 As LakeUI.HtmlColorLabel
        Public ReadOnly 控件 As Control
        Public ReadOnly 类型 As 项类型
        Public ReadOnly 高度 As Integer
        Public ReadOnly 右对齐 As Boolean
        Public 值标签 As LakeUI.HtmlColorLabel

        Public Sub New(名称 As LakeUI.HtmlColorLabel, 控件 As Control, 类型 As 项类型,
                      高度 As Integer, Optional 右对齐 As Boolean = False)
            Me.名称 = 名称
            Me.控件 = 控件
            Me.类型 = 类型
            Me.高度 = 高度
            Me.右对齐 = 右对齐
        End Sub
    End Class

    Private NotInheritable Class 渲染卡
        Public ReadOnly 面板 As LakeUI.ModernPanel
        Public ReadOnly 标题 As LakeUI.HtmlColorLabel
        Public ReadOnly 说明 As LakeUI.HtmlColorLabel
        Public ReadOnly 开关 As LakeUI.ModernCheckBox
        Public ReadOnly 项 As New List(Of 卡片项)()
        Public 高度 As Integer

        Public Sub New(面板 As LakeUI.ModernPanel, 标题 As LakeUI.HtmlColorLabel,
                      说明 As LakeUI.HtmlColorLabel, 开关 As LakeUI.ModernCheckBox)
            Me.面板 = 面板
            Me.标题 = 标题
            Me.说明 = 说明
            Me.开关 = 开关
        End Sub
    End Class

    Private ReadOnly 标题字体 As New Font("Microsoft YaHei UI", 13.5F, FontStyle.Bold)
    Private ReadOnly 卡片标题字体 As New Font("Microsoft YaHei UI", 10.0F, FontStyle.Bold)
    Private ReadOnly 说明字体 As New Font("Microsoft YaHei UI", 8.5F)
    Private ReadOnly 控件字体 As New Font("Microsoft YaHei UI", 9.0F)
    Private ReadOnly 按钮字体 As New Font("Microsoft YaHei UI", 8.5F)

    Private ReadOnly 页标题 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 页说明 As New LakeUI.HtmlColorLabel()
    Friend ReadOnly 端点标签 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 内容标签 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 状态标签 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 提示标签 As New LakeUI.HtmlColorLabel()

    Private ReadOnly 卡片集合 As New List(Of 渲染卡)()
    Private ReadOnly 滑条集合 As New List(Of 卡片项)()

    Friend ReadOnly 主增益 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 声床策略 As New LakeUI.ModernComboBox()
    Friend ReadOnly HOA阶数 As New LakeUI.ModernComboBox()
    Friend ReadOnly 对象宽度 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 对象扩散 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 单声道检查 As New LakeUI.ModernCheckBox()
    Friend ReadOnly 低音开关 As New LakeUI.ModernCheckBox()
    Friend ReadOnly 低音分频 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 低音增益 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 限幅开关 As New LakeUI.ModernCheckBox()
    Friend ReadOnly 限幅阈值 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 限幅释放 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 头宽 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 耳高 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 双耳时差 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 亮度 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 交叉馈送 As New LakeUI.ExcellentTrackBar()

    Friend ReadOnly 输入电平 As New LakeUI.ExcellentProgressBar()
    Friend ReadOnly 输出电平 As New LakeUI.ExcellentProgressBar()
    Friend ReadOnly 限幅电平 As New LakeUI.ExcellentProgressBar()
    Friend ReadOnly LFE电平 As New LakeUI.ExcellentProgressBar()
    Private ReadOnly 输入值标签 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 输出值标签 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 限幅值标签 As New LakeUI.HtmlColorLabel()
    Private ReadOnly LFE值标签 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 削波标签 As New LakeUI.HtmlColorLabel()
    Friend ReadOnly 重置电平 As New LakeUI.ModernButton()
    Friend ReadOnly Iamf归一化 As New LakeUI.ModernComboBox()
    Friend ReadOnly Iamf呈现 As New LakeUI.ModernComboBox()
    Friend ReadOnly 扬声器选择 As New LakeUI.ModernComboBox()
    Friend ReadOnly 扬声器启用 As New LakeUI.ModernCheckBox()
    Friend ReadOnly 扬声器低音送出 As New LakeUI.ModernCheckBox()
    Friend ReadOnly 扬声器微调 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 扬声器延迟 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 扬声器低音电平 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 应用扬声器 As New LakeUI.ModernButton()
    Friend ReadOnly 重置扬声器 As New LakeUI.ModernButton()
    Friend ReadOnly 测试模式 As New LakeUI.ModernComboBox()
    Friend ReadOnly 测试电平 As New LakeUI.ExcellentTrackBar()
    Friend ReadOnly 测试按钮 As New LakeUI.ModernButton()
    Friend 测试许可 As Func(Of Boolean)
    Private 测试中 As Boolean
    Private 停止失败 As Boolean
    Private 测试标识 As UInteger = 1UI
    Private 测试期限 As Long
    Private ReadOnly 校准草稿 As New Dictionary(Of UInteger, 声航扬声器校准)()
    Private ReadOnly 草稿基线 As New Dictionary(Of UInteger, 声航扬声器校准)()
    Private ReadOnly 取消扬声器 As New LakeUI.ModernButton()
    Private 配置成功 As Boolean
    Private ReadOnly 扬声器状态 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 扬声器列表 As New List(Of 声航扬声器校准)()
    Private 正在同步扬声器 As Boolean
    Private ReadOnly Iamf呈现标识 As New List(Of UInteger)()
    Private ReadOnly Iamf状态标签 As New LakeUI.HtmlColorLabel()
    Private ReadOnly Iamf响度标签 As New LakeUI.HtmlColorLabel()
    Private ReadOnly Iamf峰值标签 As New LakeUI.HtmlColorLabel()
    Friend ReadOnly 瞬时响度 As New LakeUI.ExcellentProgressBar()
    Friend ReadOnly 短时响度 As New LakeUI.ExcellentProgressBar()
    Friend ReadOnly 综合响度 As New LakeUI.ExcellentProgressBar()
    Friend ReadOnly 范围响度 As New LakeUI.ExcellentProgressBar()
    Friend ReadOnly 瞬时响度值 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 短时响度值 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 综合响度值 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 范围响度值 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 真峰值标签 As New LakeUI.HtmlColorLabel()
    Friend ReadOnly 重置响度 As New LakeUI.ModernButton()

    Friend ReadOnly 预设 As New LakeUI.ModernComboBox()
    Friend ReadOnly 槽A按钮 As New LakeUI.ModernButton()
    Friend ReadOnly 槽B按钮 As New LakeUI.ModernButton()
    Friend ReadOnly 导入按钮 As New LakeUI.ModernButton()
    Friend ReadOnly 导出按钮 As New LakeUI.ModernButton()
    Friend ReadOnly 保存用户预设按钮 As New LakeUI.ModernButton()
    Friend ReadOnly 删除用户预设按钮 As New LakeUI.ModernButton()
    Friend ReadOnly 恢复默认 As New LakeUI.ModernButton()

    Private 正在同步 As Boolean
    Private 正在拖动 As Boolean
    Private 当前配置 As New 声航渲染配置()
    Private 当前能力 As 声航渲染能力
    Private 当前场景 As 声航场景
    Private 当前槽 As String = "A"
    Private 槽A As New 声航渲染配置()
    Private 槽B As New 声航渲染配置()
    Private 已初始化槽 As Boolean
    Private 输入保持Db As Single = -120.0F
    Private 输出保持Db As Single = -120.0F
    Private 限幅保持Db As Single
    Private LFE保持Db As Single = -120.0F
    Private 已释放字体 As Boolean
    Private ReadOnly 用户预设库存储 As 声航用户预设存储
    Private Shared ReadOnly 内置预设名称 As String() = {"直通", "电影", "音乐", "夜间", "耳机"}
    Private 当前用户预设名称 As String = Nothing

    Private Shared ReadOnly JSON选项 As New JsonSerializerOptions With {
        .WriteIndented = True,
        .IncludeFields = True,
        .AllowDuplicateProperties = False,
        .UnmappedMemberHandling = System.Text.Json.Serialization.JsonUnmappedMemberHandling.Disallow
    }

    Friend Sub New(Optional 预设存储 As 声航用户预设存储 = Nothing)
        用户预设库存储 = If(预设存储, New 声航用户预设存储())
        BackColor = Color.Transparent
        BackColor1 = 声航界面主题.背景
        BorderSize = 0
        ScrollBarMode = ScrollMode.Vertical
        ScrollBarWidth = 8
        VerticalScrollStep = 56
        ScrollBarTrackColor = Color.FromArgb(18, 220, 220, 220)
        ScrollBarThumbColor = Color.FromArgb(48, 220, 220, 220)
        ScrollBarThumbHoverColor = Color.FromArgb(80, 220, 220, 220)

        页标题.AutoSize = True
        页标题.BackColor = Color.Transparent
        页标题.Font = 标题字体
        页标题.ForeColor = 声航界面主题.强调
        页标题.Text = "渲染与监听"
        Controls.Add(页标题)

        页说明.AutoSize = True
        页说明.BackColor = Color.Transparent
        页说明.Font = 说明字体
        页说明.ForeColor = 声航界面主题.次要
        页说明.Text = "统一空间引擎的监听控制台：声床路由、HOA 阶数、对象宽度、低音管理、" &
            "峰值限幅、双耳 HRTF、BS.1770 空间引擎输出响度与真峰值，以及最后一帧的真实电平。"
        Controls.Add(页说明)

        端点标签.AutoSize = True
        端点标签.BackColor = Color.Transparent
        端点标签.Font = 说明字体
        端点标签.ForeColor = Color.FromArgb(220, 220, 220)
        端点标签.Text = "端点：未连接"
        Controls.Add(端点标签)

        内容标签.AutoSize = True
        内容标签.BackColor = Color.Transparent
        内容标签.Font = 说明字体
        内容标签.ForeColor = 声航界面主题.次要
        内容标签.Text = "当前内容：无活动空间场景"
        Controls.Add(内容标签)

        构建监听卡()
        构建低音卡()
        构建扬声器卡()
        构建限幅卡()
        构建双耳卡()
        构建电平卡()
        构建Iamf卡()
        构建响度卡()

        样式工具按钮(恢复默认, "恢复默认", 96)
        AddHandler 恢复默认.Click, Sub()
                                        Dim 默认 As New 声航渲染配置()
                                        应用配置(默认)
                                    End Sub
        Controls.Add(恢复默认)

        预设.BackColor = Color.Transparent
        预设.BackColor1 = 声航界面主题.表面
        预设.BorderColor = Color.FromArgb(40, 220, 220, 220)
        预设.BorderSize = 0
        预设.BorderRadius = 5
        预设.DropDownBackdropMode = LakeUI.PopupBackdropMode.Auto
        预设.DropDownItemHeight = 30
        预设.DropDownSelectedColor = Color.FromArgb(40, 220, 220, 220)
        预设.DropDownHoverColor = Color.FromArgb(24, 220, 220, 220)
        预设.Font = 控件字体
        预设.ForeColor = Color.FromArgb(220, 220, 220)
        预设.Items.AddRange(New String() {"预设…", "直通", "电影", "音乐", "夜间", "耳机"})
        预设.SelectedIndex = 0
        AddHandler 预设.SelectedIndexChanged, AddressOf 预设选择
        刷新用户预设列表()
        Controls.Add(预设)

        样式工具按钮(槽A按钮, "A", 38)
        样式工具按钮(槽B按钮, "B", 38)
        槽A按钮.ToolTipText = "渲染配置槽 A：提交整套渲染参数。同源、延迟对齐的平滑 A/B 请使用设备处理页。"
        槽B按钮.ToolTipText = "渲染配置槽 B：提交整套渲染参数。同源、延迟对齐的平滑 A/B 请使用设备处理页。"
        AddHandler 槽A按钮.Click, Sub() 切换槽("A")
        AddHandler 槽B按钮.Click, Sub() 切换槽("B")
        Controls.Add(槽A按钮)
        Controls.Add(槽B按钮)

        样式工具按钮(导入按钮, "导入", 62)
        样式工具按钮(导出按钮, "导出", 62)
        AddHandler 导入按钮.Click, Sub() 导入配置()
        AddHandler 导出按钮.Click, Sub() 导出配置()
        Controls.Add(导入按钮)
        Controls.Add(导出按钮)

        样式工具按钮(保存用户预设按钮, "存预设", 62)
        样式工具按钮(删除用户预设按钮, "删预设", 62)
        AddHandler 保存用户预设按钮.Click, Sub() 保存用户预设()
        AddHandler 删除用户预设按钮.Click, Sub() 删除用户预设()
        Controls.Add(保存用户预设按钮)
        Controls.Add(删除用户预设按钮)

        状态标签.AutoSize = True
        状态标签.BackColor = Color.Transparent
        状态标签.Font = 说明字体
        状态标签.ForeColor = 声航界面主题.次要
        状态标签.Text = "等待内核渲染能力…"
        Controls.Add(状态标签)

        提示标签.AutoSize = True
        提示标签.BackColor = Color.Transparent
        提示标签.Font = 说明字体
        提示标签.ForeColor = 声航界面主题.次要
        提示标签.Text = "设备处理页可导入已设计的校正 FIR；测量 IR 不能直接作为校正滤镜。" &
            "可选 SOFA 与手动姿态旋转也在设备处理页，当前没有自动头部跟踪。" &
            "本页 A/B 为整套渲染配置槽；同源、延迟对齐的平滑 A/B 请用设备处理页。" &
            "空间引擎输出响度为限幅后、主音量前的 BS.1770 测量，IAMF 归一化只使用流内声明元数据。"
        Controls.Add(提示标签)

        AddHandler ClientSizeChanged, Sub() 重新布局()
        重新布局()
        同步(当前配置, Nothing)
    End Sub

    Private Sub 构建监听卡()
        Dim 卡 = 新建卡片("监听输出与路由",
            "主增益和单声道检查作用于最终监听输出；声床策略只改声床，HOA/对象参数只对相应元素生效。", Nothing)
        添加滑条(卡, "主增益 (dB)", 主增益, -60.0R, 12.0R, 0.5R, 1)
        添加下拉(卡, "声床策略", 声床策略,
            New String() {"自动（按内容）", "直通（按扬声器名）", "下混", "上混（仅补位）", "双耳化", "关闭"})
        添加下拉(卡, "HOA 最高阶", HOA阶数,
            New String() {"自动（最高 2 阶）", "0 阶（仅 W）", "1 阶", "2 阶"})
        添加滑条(卡, "对象宽度 (%)", 对象宽度, 0.0R, 200.0R, 5.0R, 0)
        添加滑条(卡, "对象扩散 (%)", 对象扩散, 0.0R, 200.0R, 5.0R, 0)
        配置开关(单声道检查, "单声道检查（折叠到中置）", AddressOf 开关变更)
        卡.面板.Controls.Add(单声道检查)
        卡.项.Add(New 卡片项(Nothing, 单声道检查, 项类型.开关, 36))
    End Sub

    Private Sub 构建低音卡()
        配置开关(低音开关, "启用低音管理", AddressOf 开关变更)
        Dim 卡 = 新建卡片("低音管理",
            "仅用于物理音箱：把主声道低频重定向到低音炮；耳机双耳链路不使用此处理。设备处理页可按实际接线设置 small/subwoofer。", 低音开关)
        添加滑条(卡, "分频频率 (Hz)", 低音分频, 20.0R, 200.0R, 1.0R, 0)
        添加滑条(卡, "LFE 送出 (dB)", 低音增益, -12.0R, 12.0R, 0.5R, 1)
    End Sub

    Private Sub 构建限幅卡()
        配置开关(限幅开关, "启用峰值限幅", AddressOf 开关变更)
        Dim 卡 = 新建卡片("峰值限幅",
            "联动峰值检测，超过阈值时整帧压回；释放时间决定回升速度。", 限幅开关)
        添加滑条(卡, "阈值 (dBFS)", 限幅阈值, -24.0R, 0.0R, 0.5R, 1)
        添加滑条(卡, "释放 (ms)", 限幅释放, 20.0R, 500.0R, 10.0R, 0)
    End Sub

    Private Sub 构建双耳卡()
        Dim 卡 = 新建卡片("双耳 HRTF",
            "参数化 HRTF：头宽与 ITD 缩放决定双耳时间差，亮度控制耳廓高频架；仅在耳机端点参与渲染。", Nothing)
        添加滑条(卡, "头宽 (%)", 头宽, 50.0R, 200.0R, 5.0R, 0)
        添加滑条(卡, "耳高", 耳高, -100.0R, 100.0R, 5.0R, 0)
        添加滑条(卡, "ITD 缩放 (%)", 双耳时差, 50.0R, 200.0R, 5.0R, 0)
        添加滑条(卡, "亮度 (dB)", 亮度, -12.0R, 12.0R, 0.5R, 1)
        添加滑条(卡, "交叉馈送 (%)", 交叉馈送, 0.0R, 50.0R, 1.0R, 0)
    End Sub

    Private Sub 构建电平卡()
        Dim 卡 = 新建卡片("空间引擎电平",
            "内核最后一帧的真实快照：输入/输出峰值、限幅衰减、LFE 与削波计数；不是 UI 动画。", Nothing)
        配置电平条(输入电平, Color.FromArgb(120, 210, 170))
        配置电平条(输出电平, Color.YellowGreen)
        配置电平条(限幅电平, Color.FromArgb(255, 190, 100))
        配置电平条(LFE电平, Color.FromArgb(200, 150, 230))
        添加电平(卡, "输入峰值", 输入电平, 输入值标签)
        添加电平(卡, "输出峰值", 输出电平, 输出值标签)
        添加电平(卡, "限幅衰减", 限幅电平, 限幅值标签)
        添加电平(卡, "LFE", LFE电平, LFE值标签)
        削波标签.AutoSize = False
        削波标签.BackColor = Color.Transparent
        削波标签.Font = 说明字体
        削波标签.ForeColor = Color.FromArgb(160, 160, 160)
        削波标签.TextAlign = LakeUI.HtmlColorLabel.TextAlignEnum.MiddleLeft
        削波标签.Text = "削波计数 0"
        卡.面板.Controls.Add(削波标签)
        卡.项.Add(New 卡片项(Nothing, 削波标签, 项类型.文本, 26))

        样式工具按钮(重置电平, "清零计数", 92)
        AddHandler 重置电平.Click, Sub() RaiseEvent 电平重置请求()
        卡.面板.Controls.Add(重置电平)
        卡.项.Add(New 卡片项(Nothing, 重置电平, 项类型.按钮, 38, True))
    End Sub

    Private Sub 构建扬声器卡()
        Dim 卡 = 新建卡片("扬声器校准",
            "按当前监听布局逐只扬声器调整微调、延迟与低音送出；测试前请降低硬件音量，未确认物理映射或安全保护时禁用测试。", Nothing)
        添加下拉(卡, "扬声器", 扬声器选择, New String() {"等待端点布局"})
        扬声器状态.AutoSize = False
        扬声器状态.BackColor = Color.Transparent
        扬声器状态.Font = 说明字体
        扬声器状态.ForeColor = Color.FromArgb(160, 160, 160)
        扬声器状态.TextAlign = LakeUI.HtmlColorLabel.TextAlignEnum.MiddleLeft
        扬声器状态.Text = "—"
        卡.面板.Controls.Add(扬声器状态)
        卡.项.Add(New 卡片项(Nothing, 扬声器状态, 项类型.文本, 26))
        配置开关(扬声器启用, "启用该扬声器", AddressOf 扬声器开关变更)
        卡.面板.Controls.Add(扬声器启用)
        卡.项.Add(New 卡片项(Nothing, 扬声器启用, 项类型.开关, 36))
        添加校准滑条(卡, "微调 (dB)", 扬声器微调, -24.0R, 12.0R, 0.5R, 1)
        添加校准滑条(卡, "延迟 (ms)", 扬声器延迟, 0.0R, 500.0R, 1.0R, 0)
        配置开关(扬声器低音送出, "低音送出到 LFE", AddressOf 扬声器开关变更)
        卡.面板.Controls.Add(扬声器低音送出)
        卡.项.Add(New 卡片项(Nothing, 扬声器低音送出, 项类型.开关, 36))
        添加校准滑条(卡, "低音送出 (dB)", 扬声器低音电平, -24.0R, 12.0R, 0.5R, 1)

        添加下拉(卡, "测试噪声", 测试模式, New String() {"白噪", "粉噪"})
        测试模式.SelectedIndex = 0
        添加校准滑条(卡, "测试电平 (dBFS)", 测试电平, -60.0R, -40.0R, 1.0R, 0)
        测试电平.Value = -40.0R
        样式工具按钮(测试按钮, "测试未授权", 152)
        卡.面板.Controls.Add(测试按钮)
        卡.项.Add(New 卡片项(Nothing, 测试按钮, 项类型.按钮, 38))
        AddHandler 测试按钮.MouseDown, AddressOf 按下测试
        AddHandler 测试按钮.MouseUp, Sub()
                                      If 测试中 Then 停止测试()
                                  End Sub
        AddHandler 测试按钮.MouseCaptureChanged, Sub()
                                                   If 测试中 AndAlso Not 测试按钮.Capture Then 停止测试()
                                               End Sub
        AddHandler VisibleChanged, Sub()
                                       If Not Visible AndAlso 需停止测试 Then 停止测试()
                                   End Sub

        样式工具按钮(应用扬声器, "应用", 80)
        样式工具按钮(重置扬声器, "全部重置", 96)
        卡.面板.Controls.Add(应用扬声器)
        卡.面板.Controls.Add(重置扬声器)
        卡.项.Add(New 卡片项(Nothing, 应用扬声器, 项类型.按钮, 38))
        卡.项.Add(New 卡片项(Nothing, 重置扬声器, 项类型.按钮, 38))

        样式工具按钮(取消扬声器, "取消草稿", 96)
        卡.面板.Controls.Add(取消扬声器)
        卡.项.Add(New 卡片项(Nothing, 取消扬声器, 项类型.按钮, 38))
        AddHandler 扬声器选择.SelectedIndexChanged, Sub()
                                                       If 正在同步扬声器 Then Return
                                                       If 需停止测试 Then 停止测试()
                                                       显示选中扬声器()
                                                   End Sub
        AddHandler 应用扬声器.Click, Sub()
                                       Dim 源 = 选中扬声器()
                                       If 源 Is Nothing Then Return
                                       If 草稿冲突(源) AndAlso MessageBox.Show(FindForm(), "内核校准已变化，仍用草稿覆盖？",
                                           "确认校准", MessageBoxButtons.YesNo, MessageBoxIcon.Warning, MessageBoxDefaultButton.Button2) <> DialogResult.Yes Then Return
                                       If 选中扬声器() IsNot 源 Then Return
                                       RaiseEvent 扬声器校准请求(读取校准(源.标识))
                                   End Sub
        AddHandler 取消扬声器.Click, Sub()
                                       Dim 源 = 选中扬声器()
                                       If 源 Is Nothing Then Return
                                       移除草稿(源.标识)
                                   End Sub
        AddHandler 重置扬声器.Click, Sub() RaiseEvent 扬声器校准重置请求()
    End Sub

    <DesignerSerializationVisibility(DesignerSerializationVisibility.Hidden)>
    Friend ReadOnly Property 需停止测试 As Boolean
        Get
            Return 测试中 OrElse 停止失败
        End Get
    End Property

    Private Function 允许开始测试() As Boolean
        ' v2 没有物理映射、实际帧流和原生硬超时保证；仅安全会话可授权。
        Dim 源 = 选中扬声器()
        Return 当前能力 IsNot Nothing AndAlso 当前能力.可用 AndAlso Not 当前能力.耳机 AndAlso
            当前能力.采样率 > 0 AndAlso 当前能力.输出声道数 > 0 AndAlso 源 IsNot Nothing AndAlso
            源.启用 AndAlso 测试许可 IsNot Nothing AndAlso 测试许可()
    End Function

    Private Sub 按下测试(sender As Object, e As MouseEventArgs)
        If e.Button <> MouseButtons.Left Then Return
        If 需停止测试 Then
            停止测试()
            Return
        End If
        If Not 允许开始测试() Then Return
        测试按钮.Capture = True
        If Not 测试按钮.Capture Then Return
        测试标识 = 选中扬声器().标识
        测试期限 = Environment.TickCount64 + 3000
        RaiseEvent 扬声器测试请求(测试标识, If(测试模式.SelectedIndex = 1, 2UI, 1UI), CSng(测试电平.Value), True)
        If 测试中 AndAlso Not 测试按钮.Capture Then 停止测试()
    End Sub

    Friend Function 停止测试() As Boolean
        测试中 = False
        停止失败 = True
        RaiseEvent 扬声器测试请求(测试标识, 1UI, -40.0F, False)
        Return Not 停止失败
    End Function

    Friend Sub 测试回执(启用 As Boolean, 成功 As Boolean)
        测试中 = 启用 AndAlso 成功
        停止失败 = Not 启用 AndAlso Not 成功
        更新测试按钮()
    End Sub

    Private Sub 更新测试按钮()
        Dim 许可 = 允许开始测试()
        If 测试中 AndAlso (Not 许可 OrElse Environment.TickCount64 >= 测试期限) Then
            停止测试()
            Return
        End If
        测试模式.Enabled = 许可 AndAlso Not 需停止测试
        测试电平.Enabled = 测试模式.Enabled
        测试按钮.Enabled = 许可 OrElse 需停止测试
        测试按钮.Text = If(停止失败, "停止失败，重试", If(测试中, "松开停止", If(许可, "按住测试 ≤ 3 秒", "测试未授权")))
    End Sub

    Private Sub 添加校准滑条(卡 As 渲染卡, 名称 As String, 条 As LakeUI.ExcellentTrackBar,
                             最小 As Double, 最大 As Double, 步长 As Double, 小数位 As Integer)
        条.BackColor = Color.Transparent
        条.Minimum = 最小
        条.Maximum = 最大
        条.SmallChange = 步长
        条.LargeChange = 步长 * 4.0R
        条.TrackColor = Color.FromArgb(120, 255, 255, 255)
        条.TrackFillColor = Color.Transparent
        条.TrackThickness = 6
        条.TrackRadius = 3
        条.ThumbColor = Color.OliveDrab
        条.ThumbBorderWidth = 0
        条.ThumbWidth = 38
        条.ThumbHeight = 28
        条.ThumbTextMode = LakeUI.ExcellentTrackBar.ThumbTextModeEnum.Value
        条.ThumbTextDecimalPlaces = 小数位
        条.ThumbTextColor = Color.White
        条.Font = 控件字体
        If 条 IsNot 测试电平 Then AddHandler 条.ValueChanged, AddressOf 扬声器开关变更
        Dim 名称标签 = 新建行标签(名称)
        卡.面板.Controls.Add(名称标签)
        卡.面板.Controls.Add(条)
        卡.项.Add(New 卡片项(名称标签, 条, 项类型.滑条, 滑条行高))
    End Sub

    Private Sub 扬声器开关变更(sender As Object, e As EventArgs)
        If 正在同步扬声器 Then Return
        Dim 源 = 选中扬声器()
        If 源 Is Nothing Then Return
        If Not 草稿基线.ContainsKey(源.标识) Then 草稿基线(源.标识) = 源
        校准草稿(源.标识) = 读取校准(源.标识)
        更新校准状态(源)
    End Sub

    Private Function 选中扬声器() As 声航扬声器校准
        Dim 索引 = 扬声器选择.SelectedIndex
        If 索引 < 0 OrElse 索引 >= 扬声器列表.Count Then Return Nothing
        Return 扬声器列表(索引)
    End Function

    Private Function 读取校准(标识 As UInteger) As 声航扬声器校准
        Return New 声航扬声器校准 With {
            .标识 = 标识, .启用 = 扬声器启用.Checked, .微调Db = CSng(扬声器微调.Value),
            .延迟Ms = CSng(扬声器延迟.Value), .低音送出 = 扬声器低音送出.Checked,
            .低音送出Db = CSng(扬声器低音电平.Value)}
    End Function

    Friend Sub 移除草稿(Optional 标识 As UInteger? = Nothing)
        If 标识.HasValue Then
            校准草稿.Remove(标识.Value)
            草稿基线.Remove(标识.Value)
        Else
            校准草稿.Clear()
            草稿基线.Clear()
        End If
        显示选中扬声器()
    End Sub

    Private Shared Function 同校准(a As 声航扬声器校准, b As 声航扬声器校准) As Boolean
        Return a.标识 = b.标识 AndAlso a.启用 = b.启用 AndAlso a.微调Db = b.微调Db AndAlso
            a.延迟Ms = b.延迟Ms AndAlso a.低音送出 = b.低音送出 AndAlso a.低音送出Db = b.低音送出Db
    End Function

    Private Function 草稿冲突(源 As 声航扬声器校准) As Boolean
        Return 草稿基线.ContainsKey(源.标识) AndAlso Not 同校准(草稿基线(源.标识), 源)
    End Function

    Private Sub 更新校准状态(源 As 声航扬声器校准)
        取消扬声器.Enabled = 源 IsNot Nothing AndAlso 校准草稿.ContainsKey(源.标识)
        If 源 Is Nothing Then
            扬声器状态.Text = "当前端点未报告可校准的扬声器布局"
        Else
            扬声器状态.Text = $"扬声器 {源.标识} · {扬声器名称(源.标识)}" &
                If(草稿冲突(源), " · 回读已变化，请核对草稿", If(取消扬声器.Enabled, " · 未应用草稿", ""))
        End If
    End Sub

    Private Sub 显示选中扬声器()
        Dim 当前 = 选中扬声器()
        更新校准状态(当前)
        If 当前 Is Nothing Then Return
        Dim 源 = If(校准草稿.ContainsKey(当前.标识), 校准草稿(当前.标识), 当前)
        正在同步扬声器 = True
        Try
            扬声器启用.Checked = 源.启用
            扬声器微调.Value = 钳制(源.微调Db, 扬声器微调)
            扬声器延迟.Value = 钳制(源.延迟Ms, 扬声器延迟)
            扬声器低音送出.Checked = 源.低音送出
            扬声器低音电平.Value = 钳制(源.低音送出Db, 扬声器低音电平)
        Finally
            正在同步扬声器 = False
        End Try
    End Sub

    Friend Sub 同步扬声器校准(列表 As IReadOnlyList(Of 声航扬声器校准))
        If 列表 Is Nothing Then 列表 = Array.Empty(Of 声航扬声器校准)()
        Dim 原选中 = 选中扬声器()
        Dim 原标识 = 扬声器列表.Select(Function(项) 项.标识).ToArray()
        Dim 新标识 = 列表.Select(Function(项) 项.标识).ToArray()
        If Not 原标识.SequenceEqual(新标识) Then
            If 需停止测试 Then 停止测试()
            Dim 原集合 As New HashSet(Of UInteger)(原标识)
            If Not 原集合.SetEquals(新标识) Then 移除草稿()
            正在同步扬声器 = True
            Try
                扬声器选择.Items.Clear()
                For Each 项 In 列表
                    扬声器选择.Items.Add(扬声器名称(项.标识))
                Next
                If 列表.Count = 0 Then 扬声器选择.Items.Add("等待端点布局")
                扬声器列表.Clear()
                扬声器列表.AddRange(列表)
                扬声器选择.SelectedIndex = Math.Max(0, 扬声器列表.FindIndex(Function(项) 原选中 IsNot Nothing AndAlso 项.标识 = 原选中.标识))
            Finally
                正在同步扬声器 = False
            End Try
        Else
            For 索引 As Integer = 0 To 列表.Count - 1
                If Not 同校准(扬声器列表(索引), 列表(索引)) Then 扬声器列表(索引) = 列表(索引)
            Next
        End If
        Dim 当前 = 选中扬声器()
        If 原选中 IsNot 当前 Then
            显示选中扬声器()
        Else
            更新校准状态(当前)
        End If
        更新扬声器可用性()
    End Sub

    Private Shared Function 扬声器名称(标识 As UInteger) As String
        Select Case 标识
            Case 1UI : Return "前左"
            Case 2UI : Return "前右"
            Case 3UI : Return "中置"
            Case 4UI : Return "LFE"
            Case 5UI : Return "后左"
            Case 6UI : Return "后右"
            Case 7UI : Return "前左中"
            Case 8UI : Return "前右中"
            Case 9UI : Return "后中"
            Case 10UI : Return "侧左"
            Case 11UI : Return "侧右"
            Case 12UI : Return "顶前左"
            Case 13UI : Return "顶前中"
            Case 14UI : Return "顶前右"
            Case 15UI : Return "顶后左"
            Case 16UI : Return "顶后中"
            Case 17UI : Return "顶后右"
            Case 18UI : Return "顶侧左"
            Case 19UI : Return "顶侧右"
            Case 20UI : Return "宽左"
            Case 21UI : Return "宽右"
            Case 22UI : Return "LFE2"
            Case Else : Return $"扬声器 {标识}"
        End Select
    End Function

    Private Sub 构建Iamf卡()
        Dim 卡 = 新建卡片("IAMF 呈现与响度",
            "数值来自流的 Mix Presentation LoudnessInfo；未声明时留空，不拿 0 LUFS 冒充测量。", Nothing)
        For Each 标签 In {Iamf状态标签, Iamf响度标签, Iamf峰值标签}
            标签.AutoSize = False
            标签.BackColor = Color.Transparent
            标签.Font = 说明字体
            标签.ForeColor = Color.FromArgb(160, 160, 160)
            标签.TextAlign = LakeUI.HtmlColorLabel.TextAlignEnum.MiddleLeft
            卡.面板.Controls.Add(标签)
            卡.项.Add(New 卡片项(Nothing, 标签, 项类型.文本, 26))
        Next
        添加下拉(卡, "Mix Presentation", Iamf呈现, New String() {"未检测到多呈现"})
        AddHandler Iamf呈现.SelectedIndexChanged, Sub()
                                                       If 正在同步 Then Return
                                                       Dim 索引 = Iamf呈现.SelectedIndex
                                                       If 索引 < 0 OrElse 索引 >= Iamf呈现标识.Count Then Return
                                                       RaiseEvent Iamf呈现请求(Iamf呈现标识(索引))
                                                   End Sub
        添加下拉(卡, "归一化目标", Iamf归一化,
            New String() {"关闭（按流原响度）", "-23 LUFS（EBU R128）", "-24 LKFS（ATSC A/85）", "-16 LUFS（流媒体）"})
        AddHandler Iamf归一化.SelectedIndexChanged, Sub()
                                                       If 正在同步 Then Return
                                                       Dim 目标 As Single = 0.0F
                                                       Select Case Iamf归一化.SelectedIndex
                                                           Case 1 : 目标 = -23.0F
                                                           Case 2 : 目标 = -24.0F
                                                           Case 3 : 目标 = -16.0F
                                                       End Select
                                                       RaiseEvent Iamf归一化请求(目标)
                                                   End Sub
    End Sub

    Private Sub 构建响度卡()
        Dim 卡 = 新建卡片("空间引擎输出响度（BS.1770）",
            "空间引擎末端的实时测量（非设备输出）：Momentary 400 ms，Short-term 3 s，Integrated 带 -70 LUFS 绝对门与相对 -10 LU 门，LRA 取 10–95 分位，True Peak 为 4× 过采样。", Nothing)
        配置电平条(瞬时响度, Color.FromArgb(120, 210, 170))
        配置电平条(短时响度, Color.YellowGreen)
        配置电平条(综合响度, Color.FromArgb(150, 190, 255))
        配置电平条(范围响度, Color.FromArgb(200, 150, 230))
        添加电平(卡, "Momentary", 瞬时响度, 瞬时响度值)
        添加电平(卡, "Short-term", 短时响度, 短时响度值)
        添加电平(卡, "Integrated", 综合响度, 综合响度值)
        添加电平(卡, "LRA", 范围响度, 范围响度值)
        真峰值标签.AutoSize = False
        真峰值标签.BackColor = Color.Transparent
        真峰值标签.Font = 说明字体
        真峰值标签.ForeColor = Color.FromArgb(160, 160, 160)
        真峰值标签.TextAlign = LakeUI.HtmlColorLabel.TextAlignEnum.MiddleLeft
        真峰值标签.Text = "True Peak — · 样本峰值 —"
        卡.面板.Controls.Add(真峰值标签)
        卡.项.Add(New 卡片项(Nothing, 真峰值标签, 项类型.文本, 26))
        样式工具按钮(重置响度, "重置积分", 92)
        AddHandler 重置响度.Click, Sub() RaiseEvent 响度重置请求()
        卡.面板.Controls.Add(重置响度)
        卡.项.Add(New 卡片项(Nothing, 重置响度, 项类型.按钮, 38, True))
    End Sub

    ''' <summary>BS.1770 实时读数；未收到 400 ms 数据时只写“测量中”，不画假值。</summary>
    Friend Sub 同步响度(电平 As 声航响度电平)
        If 电平 Is Nothing OrElse Not 电平.可用 OrElse Not 电平.有效 Then
            清零响度()
            Return
        End If
        瞬时响度.Value = Db到刻度(电平.瞬时Lufs)
        短时响度.Value = Db到刻度(电平.短时Lufs)
        综合响度.Value = Db到刻度(电平.综合Lufs)
        范围响度.Value = CInt(Math.Clamp(电平.响度范围Lu / 30.0F * 1000.0F, 0.0F, 1000.0F))
        瞬时响度值.Text = 格式化响度(电平.瞬时Lufs)
        短时响度值.Text = 格式化响度(电平.短时Lufs)
        综合响度值.Text = 格式化响度(电平.综合Lufs)
        范围响度值.Text = $"{电平.响度范围Lu:0.0} LU"
        真峰值标签.Text = $"True Peak {电平.最大真峰值Dbtp:0.0} dBTP · 样本峰值 {电平.样本峰值Dbfs:0.0} dBFS · {电平.块数} 块"
    End Sub

    Private Sub 清零响度()
        瞬时响度.Value = 0
        短时响度.Value = 0
        综合响度.Value = 0
        范围响度.Value = 0
        瞬时响度值.Text = "—"
        短时响度值.Text = "—"
        综合响度值.Text = "—"
        范围响度值.Text = "—"
        真峰值标签.Text = "True Peak — · 样本峰值 —"
    End Sub

    Private Shared Function 格式化响度(Lufs As Single) As String
        If Lufs <= -100.0F Then Return "—"
        Return $"{Lufs:0.0} LUFS"
    End Function

    Private Function 新建卡片(标题 As String, 说明 As String,
                               开关 As LakeUI.ModernCheckBox) As 渲染卡
        Dim 面板 As New LakeUI.ModernPanel With {
            .BackColor = Color.Transparent,
            .BackColor1 = Color.FromArgb(32, 32, 32),
            .BorderColor = Color.FromArgb(52, 52, 52),
            .BorderSize = 1,
            .BorderRadius = 5
        }
        Dim 标题标签 As New LakeUI.HtmlColorLabel With {
            .AutoSize = True,
            .BackColor = Color.Transparent,
            .Font = 卡片标题字体,
            .ForeColor = Color.FromArgb(220, 220, 220),
            .Text = 标题
        }
        面板.Controls.Add(标题标签)
        Dim 说明标签 As New LakeUI.HtmlColorLabel With {
            .AutoSize = True,
            .BackColor = Color.Transparent,
            .Font = 说明字体,
            .ForeColor = Color.FromArgb(160, 160, 160),
            .Text = 说明
        }
        面板.Controls.Add(说明标签)
        If 开关 IsNot Nothing Then 面板.Controls.Add(开关)

        Dim 卡 As New 渲染卡(面板, 标题标签, 说明标签, 开关)
        卡片集合.Add(卡)
        Controls.Add(面板)
        Return 卡
    End Function

    Private Sub 添加滑条(卡 As 渲染卡, 名称 As String, 条 As LakeUI.ExcellentTrackBar,
                         最小 As Double, 最大 As Double, 步长 As Double, 小数位 As Integer)
        条.BackColor = Color.Transparent
        条.Minimum = 最小
        条.Maximum = 最大
        条.SmallChange = 步长
        条.LargeChange = 步长 * 4.0R
        条.TrackColor = Color.FromArgb(120, 255, 255, 255)
        条.TrackFillColor = Color.Transparent
        条.TrackThickness = 6
        条.TrackRadius = 3
        条.ThumbColor = Color.OliveDrab
        条.ThumbBorderWidth = 0
        条.ThumbWidth = 38
        条.ThumbHeight = 28
        条.ThumbTextMode = LakeUI.ExcellentTrackBar.ThumbTextModeEnum.Value
        条.ThumbTextDecimalPlaces = 小数位
        条.ThumbTextColor = Color.White
        条.Font = 控件字体
        AddHandler 条.MouseDown, Sub() 正在拖动 = True
        AddHandler 条.MouseUp, AddressOf 滑条提交
        AddHandler 条.KeyUp, AddressOf 滑条提交

        Dim 名称标签 = 新建行标签(名称)
      卡.面板.Controls.Add(名称标签)
      卡.面板.Controls.Add(条)
      Dim 项 As New 卡片项(名称标签, 条, 项类型.滑条, 滑条行高)
      卡.项.Add(项)
      滑条集合.Add(项)
    End Sub

    Private Sub 添加下拉(卡 As 渲染卡, 名称 As String, 组合 As LakeUI.ModernComboBox,
                         项目 As String())
      组合.BackColor = Color.Transparent
      组合.BackColor1 = Color.FromArgb(32, 32, 32)
      组合.BorderColor = Color.FromArgb(52, 52, 52)
      组合.BorderSize = 0
       组合.BorderRadius = 5
      组合.DropDownBackdropMode = LakeUI.PopupBackdropMode.Auto
      组合.DropDownItemHeight = 30
      组合.DropDownSelectedColor = Color.FromArgb(40, 220, 220, 220)
      组合.DropDownHoverColor = Color.FromArgb(24, 220, 220, 220)
      组合.Font = 控件字体
      组合.ForeColor = Color.FromArgb(220, 220, 220)
      组合.Items.Clear()
      组合.Items.AddRange(项目)
      组合.SelectedIndex = 0
        If 组合 Is 声床策略 OrElse 组合 Is HOA阶数 Then AddHandler 组合.SelectedIndexChanged, AddressOf 下拉变更
       Dim 名称标签 = 新建行标签(名称)
      卡.面板.Controls.Add(名称标签)
      卡.面板.Controls.Add(组合)
      卡.项.Add(New 卡片项(名称标签, 组合, 项类型.下拉, 下拉行高))
   End Sub
   Private Sub 添加电平(卡 As 渲染卡, 名称 As String, 条 As LakeUI.ExcellentProgressBar,
                          值标签 As LakeUI.HtmlColorLabel)
        条.Text = String.Empty
       Dim 名称标签 = 新建行标签(名称)
       值标签.AutoSize = False
       值标签.BackColor = Color.Transparent
       值标签.Font = 说明字体
        值标签.ForeColor = Color.FromArgb(220, 220, 220)
       值标签.TextAlign = LakeUI.HtmlColorLabel.TextAlignEnum.MiddleRight
       值标签.Text = "—"
       卡.面板.Controls.Add(名称标签)
       卡.面板.Controls.Add(条)
       卡.面板.Controls.Add(值标签)
       Dim 项 As New 卡片项(名称标签, 条, 项类型.电平, 电平行高) With {.值标签 = 值标签}
       卡.项.Add(项)
   End Sub
   Private Function 新建行标签(文本 As String) As LakeUI.HtmlColorLabel
       Return New LakeUI.HtmlColorLabel With {
           .AutoSize = False,
           .BackColor = Color.Transparent,
           .Font = 控件字体,
            .ForeColor = Color.FromArgb(220, 220, 220),
           .TextAlign = LakeUI.HtmlColorLabel.TextAlignEnum.MiddleLeft,
           .Text = 文本
       }
   End Function
   Private Sub 配置开关(开关 As LakeUI.ModernCheckBox, 文本 As String,
                         处理器 As EventHandler)
       开关.AutoSize = True
       开关.BackColor = Color.Transparent
       开关.BoxBorderRadius = 5
       开关.BoxBorderSize = 0
       开关.BoxCheckedBackColor = Color.OliveDrab
       开关.BoxUncheckedBackColor = Color.FromArgb(60, 220, 220, 220)
       开关.BoxInnerPadding = 7
       开关.BoxSize = 24
       开关.BoxTextSpacing = 10
       开关.ClickAnywhere = True
        开关.ForeColor = Color.FromArgb(220, 220, 220)
       开关.Font = 控件字体
       开关.Text = 文本
       AddHandler 开关.CheckedChanged, 处理器
   End Sub
   Private Sub 配置电平条(条 As LakeUI.ExcellentProgressBar, 填充 As Color)
       条.Minimum = 0
       条.Maximum = 1000
       条.Value = 0
       条.BackColor = Color.Transparent
        条.BackColor1 = Color.FromArgb(32, 32, 32)
        条.TrackColor = Color.FromArgb(48, 48, 48)
       条.FillColor = 填充
        条.BorderColor = Color.FromArgb(52, 52, 52)
       条.BorderSize = 1
       条.BorderRadius = 5
       条.AnimationDuration = 80
       条.AnimationFPS = 30
       条.TextAlign = ContentAlignment.MiddleRight
       条.TextPadding = New Padding(8, 0, 8, 0)
       条.Font = New Font("Microsoft YaHei UI", 8.5F)
        条.ForeColor = Color.FromArgb(220, 220, 220)
       条.Text = "—"
   End Sub

   Private Sub 样式工具按钮(按钮 As LakeUI.ModernButton, 文本 As String, 宽度 As Integer)
       按钮.AutoSize = False
       按钮.Size = New Size(宽度, 32)
       按钮.BackColor = Color.Transparent
        按钮.BackColor1 = Color.FromArgb(48, 48, 48)
        按钮.BorderColor = Color.FromArgb(52, 52, 52)
        按钮.BorderSize = 0
        按钮.BorderRadius = 5
        按钮.ForeColor = Color.FromArgb(220, 220, 220)
        按钮.HoverBackColor1 = Color.FromArgb(40, 220, 220, 220)
        按钮.PressedBackColor1 = Color.FromArgb(80, 220, 220, 220)
       按钮.Font = 按钮字体
       按钮.Text = 文本
   End Sub

   Private Sub 滑条提交(sender As Object, e As EventArgs)
       正在拖动 = False
       If 正在同步 Then Return
       应用配置(读取控件())
   End Sub

   Private Sub 下拉变更(sender As Object, e As EventArgs)
       If 正在同步 Then Return
       If sender Is 声床策略 Then
           If 声床策略.SelectedIndex = CInt(声航声床策略.双耳化) AndAlso
               (当前能力 Is Nothing OrElse Not 当前能力.耳机) Then
               RaiseEvent 操作反馈("双耳化只在耳机端点上可用；当前是扬声器端点。")
               正在同步 = True
               Try
                   声床策略.SelectedIndex = CInt(当前配置.声床策略)
               Finally
                   正在同步 = False
               End Try
               Return
           End If
           If 声床策略.SelectedIndex = CInt(声航声床策略.关闭) AndAlso
               当前能力 IsNot Nothing AndAlso 当前能力.耳机 Then
               RaiseEvent 操作反馈("关闭声床需要与输出布局相同的扬声器端点。")
               正在同步 = True
               Try
                   声床策略.SelectedIndex = CInt(当前配置.声床策略)
               Finally
                   正在同步 = False
               End Try
               Return
           End If
       End If
       应用配置(读取控件())
   End Sub

   Private Sub 开关变更(sender As Object, e As EventArgs)
       If 正在同步 Then Return
       应用配置(读取控件())
   End Sub

    Private Sub 预设选择(sender As Object, e As EventArgs)
        If 正在同步 OrElse 预设.SelectedIndex <= 0 Then Return
        Dim 名称 = 预设.SelectedItem?.ToString()
       正在同步 = True
       Try
           预设.SelectedIndex = 0
        Finally
            正在同步 = False
        End Try
        If String.IsNullOrEmpty(名称) Then Return
        If 内置预设名称.Any(Function(内置) String.Equals(内置, 名称, StringComparison.OrdinalIgnoreCase)) Then
            当前用户预设名称 = Nothing
            Dim 值 = 生成预设(名称)
            If 应用配置(值) Then
                RaiseEvent 操作反馈($"已加载内置预设：{名称}")
            End If
            Return
        End If

        Dim 用户值 As 声航渲染配置 = Nothing
         If Not 用户预设库存储.TryLoad(名称, 用户值) Then
             当前用户预设名称 = Nothing
             RaiseEvent 操作反馈("预设“" & 名称 & "”读取失败，文件可能已损坏或不再可用。")
             刷新用户预设列表()
             更新端点文案()
             Return
         End If
         If 应用配置(用户值) Then
             当前用户预设名称 = 名称
             RaiseEvent 操作反馈("已加载用户预设：" & 名称)
         Else
             RaiseEvent 操作反馈("用户预设“" & 名称 & "”未能提交到当前渲染端点。")
         End If
         更新端点文案()
     End Sub

    Private Sub 刷新用户预设列表()
        If 预设 Is Nothing Then Return
        正在同步 = True
        Try
            预设.Items.Clear()
            预设.Items.Add("预设…")
            For Each 名称 In 内置预设名称
                预设.Items.Add(名称)
            Next
            For Each 名称 In 用户预设库存储.ListNames()
                If Not 内置预设名称.Any(Function(内置) String.Equals(内置, 名称, StringComparison.OrdinalIgnoreCase)) Then
                    预设.Items.Add(名称)
                End If
            Next
            预设.SelectedIndex = 0
        Finally
            正在同步 = False
        End Try
    End Sub

    Private Sub 保存用户预设()
        If 当前能力 Is Nothing OrElse Not 当前能力.可用 Then Return
        Dim 名称 = LakeUI.ExInputBox(FindForm(),
            "输入用户预设名称（最多 48 个字符；不能与内置预设重名）",
            "保存用户预设")
        If String.IsNullOrWhiteSpace(名称) Then Return
        名称 = 名称.Trim()

        Dim 已存在 = 用户预设库存储.ListNames().Any(
            Function(现有) String.Equals(现有, 名称, StringComparison.OrdinalIgnoreCase))
        If 已存在 AndAlso MessageBox.Show(FindForm(), "用户预设“" & 名称 & "”已存在，覆盖它？",
            "保存用户预设", MessageBoxButtons.YesNo, MessageBoxIcon.Question,
            MessageBoxDefaultButton.Button2) <> DialogResult.Yes Then Return

        Dim 错误 As String = Nothing
        If Not 用户预设库存储.TrySave(名称, 当前配置, 错误) Then
            RaiseEvent 操作反馈($"保存用户预设失败：{错误}")
            Return
        End If
        当前用户预设名称 = 名称
        刷新用户预设列表()
        RaiseEvent 操作反馈($"已保存用户预设：{名称}")
        更新端点文案()
    End Sub

    Private Sub 删除用户预设()
        Dim 名称 = 当前用户预设名称
        If String.IsNullOrWhiteSpace(名称) Then
            RaiseEvent 操作反馈("请先从预设下拉框加载一个用户预设。")
            Return
        End If
        If MessageBox.Show(FindForm(), "删除用户预设“" & 名称 & "”？",
            "删除用户预设", MessageBoxButtons.YesNo, MessageBoxIcon.Warning,
            MessageBoxDefaultButton.Button2) <> DialogResult.Yes Then Return

        Dim 错误 As String = Nothing
        If Not 用户预设库存储.TryDelete(名称, 错误) Then
            RaiseEvent 操作反馈($"删除用户预设失败：{错误}")
            Return
        End If
        当前用户预设名称 = Nothing
        刷新用户预设列表()
        RaiseEvent 操作反馈($"已删除用户预设：{名称}")
        更新端点文案()
    End Sub

   Private Function 生成预设(名称 As String) As 声航渲染配置
       Dim 值 = 当前配置.复制()
       Select Case 名称
           Case "直通"
               值.声床策略 = 声航声床策略.直通
               值.单声道检查 = False
               值.低音管理 = False
               值.限幅 = False
               值.主增益Db = 0.0F
               值.头宽缩放 = 1.0F
               值.耳高 = 0.0F
               值.双耳时差缩放 = 1.0F
               值.亮度Db = 0.0F
               值.交叉馈送 = 0.0F
           Case "电影"
               值.声床策略 = 声航声床策略.自动
               值.低音管理 = True
               值.低音分频Hz = 80.0F
               值.低音增益Db = 3.0F
               值.限幅 = True
               值.限幅阈值Db = -1.0F
               值.限幅释放Ms = 120.0F
               值.头宽缩放 = 1.05F
               值.亮度Db = 1.0F
               值.交叉馈送 = 0.03F
               值.主增益Db = 0.0F
           Case "音乐"
               值.声床策略 = 声航声床策略.自动
               值.低音管理 = False
               值.限幅 = True
               值.限幅阈值Db = -0.5F
               值.限幅释放Ms = 200.0F
               值.头宽缩放 = 1.0F
               值.亮度Db = 1.5F
               值.交叉馈送 = 0.08F
               值.主增益Db = 0.0F
           Case "夜间"
               值.声床策略 = 声航声床策略.自动
               值.低音管理 = True
               值.低音分频Hz = 60.0F
               值.低音增益Db = -2.0F
               值.限幅 = True
               值.限幅阈值Db = -12.0F
               值.限幅释放Ms = 80.0F
               值.主增益Db = -6.0F
           Case "耳机"
               值.声床策略 = If(当前能力 IsNot Nothing AndAlso 当前能力.耳机,
                   声航声床策略.双耳化, 声航声床策略.自动)
               值.低音管理 = True
               值.低音分频Hz = 70.0F
               值.低音增益Db = 2.0F
               值.限幅 = True
               值.限幅阈值Db = -1.0F
               值.限幅释放Ms = 120.0F
               值.头宽缩放 = 1.0F
               值.亮度Db = 0.0F
               值.交叉馈送 = 0.12F
               值.主增益Db = 0.0F
       End Select
       Return 值.已规范化()
   End Function

   Friend Sub 配置写入回执(成功 As Boolean)
       配置成功 = 成功
   End Sub

   Private Function 应用配置(配置 As 声航渲染配置, Optional 目标槽 As String = Nothing) As Boolean
       Dim 规范 = 配置.已规范化()
       配置成功 = False
       RaiseEvent 配置提交(规范.复制())
       If Not 配置成功 Then
           同步(当前配置, 当前能力)
           Return False
       End If
       If 目标槽 IsNot Nothing Then 当前槽 = 目标槽
       同步(规范, 当前能力)
       Return True
   End Function

   Private Sub 切换槽(目标 As String)
       If 目标 = 当前槽 Then Return
       应用配置(If(目标 = "A", 槽A, 槽B), 目标)
   End Sub

   Private Sub 更新槽按钮()
        槽A按钮.ForeColor = If(当前槽 = "A", Color.YellowGreen, Color.FromArgb(160, 160, 160))
        槽B按钮.ForeColor = If(当前槽 = "B", Color.YellowGreen, Color.FromArgb(160, 160, 160))
        槽A按钮.BackColor1 = If(当前槽 = "A", Color.OliveDrab, Color.FromArgb(48, 48, 48))
        槽B按钮.BackColor1 = If(当前槽 = "B", Color.OliveDrab, Color.FromArgb(48, 48, 48))
   End Sub

   Private Function 读取控件() As 声航渲染配置
       Return New 声航渲染配置 With {
           .主增益Db = CSng(主增益.Value),
           .声床策略 = CType(Math.Clamp(声床策略.SelectedIndex, 0, 5), 声航声床策略),
           .HOA最大阶数 = If(HOA阶数.SelectedIndex <= 0, 2UI, CUInt(HOA阶数.SelectedIndex - 1)),
           .单声道检查 = 单声道检查.Checked,
           .对象宽度缩放 = CSng(对象宽度.Value / 100.0R),
           .对象扩散缩放 = CSng(对象扩散.Value / 100.0R),
           .头宽缩放 = CSng(头宽.Value / 100.0R),
           .耳高 = CSng(耳高.Value / 100.0R),
           .双耳时差缩放 = CSng(双耳时差.Value / 100.0R),
           .亮度Db = CSng(亮度.Value),
           .交叉馈送 = CSng(交叉馈送.Value / 100.0R),
           .低音管理 = 低音开关.Checked,
           .低音分频Hz = CSng(低音分频.Value),
           .低音增益Db = CSng(低音增益.Value),
           .限幅 = 限幅开关.Checked,
           .限幅阈值Db = CSng(限幅阈值.Value),
           .限幅释放Ms = CSng(限幅释放.Value)
       }
   End Function

   ''' <summary>用内核回读同步控件；正在拖动时不覆盖用户手感。</summary>
   Friend Sub 同步(配置 As 声航渲染配置, 能力 As 声航渲染能力)
       If 配置 Is Nothing Then 配置 = New 声航渲染配置()
       当前能力 = 能力
       If 正在拖动 Then
           更新端点文案()
           Return
       End If
       当前配置 = 配置.复制().已规范化()
       If Not 已初始化槽 Then
           已初始化槽 = True
           槽A = 当前配置.复制()
           槽B = 当前配置.复制()
       End If
       If 当前槽 = "A" Then 槽A = 当前配置.复制() Else 槽B = 当前配置.复制()
       正在同步 = True
       Try
           主增益.Value = 钳制(当前配置.主增益Db, 主增益)
           声床策略.SelectedIndex = Math.Clamp(CInt(当前配置.声床策略), 0, 5)
           HOA阶数.SelectedIndex = If(当前配置.HOA最大阶数 >= 2UI, 0,
               CInt(当前配置.HOA最大阶数) + 1)
           单声道检查.Checked = 当前配置.单声道检查
           对象宽度.Value = 钳制(当前配置.对象宽度缩放 * 100.0F, 对象宽度)
           对象扩散.Value = 钳制(当前配置.对象扩散缩放 * 100.0F, 对象扩散)
           头宽.Value = 钳制(当前配置.头宽缩放 * 100.0F, 头宽)
           耳高.Value = 钳制(当前配置.耳高 * 100.0F, 耳高)
           双耳时差.Value = 钳制(当前配置.双耳时差缩放 * 100.0F, 双耳时差)
           亮度.Value = 钳制(当前配置.亮度Db, 亮度)
           交叉馈送.Value = 钳制(当前配置.交叉馈送 * 100.0F, 交叉馈送)
           低音开关.Checked = 当前配置.低音管理
           低音分频.Value = 钳制(当前配置.低音分频Hz, 低音分频)
           低音增益.Value = 钳制(当前配置.低音增益Db, 低音增益)
           限幅开关.Checked = 当前配置.限幅
           限幅阈值.Value = 钳制(当前配置.限幅阈值Db, 限幅阈值)
           限幅释放.Value = 钳制(当前配置.限幅释放Ms, 限幅释放)
       Finally
           正在同步 = False
       End Try
       更新槽按钮()
       更新端点文案()
   End Sub

   ''' <summary>只刷新能力/端点文案，不动滑块数值（回读失败时使用）。</summary>
   Friend Sub 同步能力(能力 As 声航渲染能力)
       当前能力 = 能力
       更新端点文案()
   End Sub

   Friend Sub 同步场景(场景 As 声航场景)
       当前场景 = 场景
       If 场景 Is Nothing Then
           内容标签.Text = "当前内容：无活动空间场景"
           Return
       End If
       Dim 声床 As Integer = 0
       Dim 对象 As Integer = 0
       Dim HOA As Integer = 0
       For Each 源 In 场景.源列表
           Select Case 源.类型
               Case 声航源类型.声床 : 声床 += 1
               Case 声航源类型.对象 : 对象 += 1
               Case 声航源类型.HOA : HOA += 1
           End Select
       Next
       内容标签.Text = $"当前内容：声床 {声床} · 对象 {对象} · HOA {HOA}"
   End Sub

   ''' <summary>刷新最后一帧的真实电平；保持值按每次刷新衰减，不做假动画。</summary>
   Friend Sub 同步电平(电平 As 声航渲染电平)
       If 电平 Is Nothing OrElse Not 电平.可用 Then
           输入保持Db = -120.0F
           输出保持Db = -120.0F
           限幅保持Db = 0.0F
           LFE保持Db = -120.0F
           输入电平.Value = 0
           输出电平.Value = 0
           限幅电平.Value = 0
           LFE电平.Value = 0
           输入电平.Text = "—"
           输出电平.Text = "—"
           限幅电平.Text = "—"
           LFE电平.Text = "—"
           输入值标签.Text = "—"
           输出值标签.Text = "—"
           限幅值标签.Text = "—"
           LFE值标签.Text = "—"
           削波标签.Text = "削波计数 —"
           Return
       End If
       Dim 输入Db = 线性转Db(电平.输入峰值)
       Dim 输出Db = 线性转Db(电平.输出峰值)
       Dim LfeDb = 线性转Db(电平.LFE峰值)
       输入保持Db = 保持(输入Db, 输入保持Db, 6.0F)
       输出保持Db = 保持(输出Db, 输出保持Db, 6.0F)
       LFE保持Db = 保持(LfeDb, LFE保持Db, 6.0F)
       限幅保持Db = Math.Max(电平.限幅衰减Db, Math.Max(0.0F, 限幅保持Db - 1.5F))
       输入电平.Value = Db到刻度(输入保持Db)
       输出电平.Value = Db到刻度(输出保持Db)
       限幅电平.Value = CInt(Math.Clamp(限幅保持Db / 24.0F * 1000.0F, 0.0F, 1000.0F))
       LFE电平.Value = Db到刻度(LFE保持Db)
       输入电平.Text = 格式化Db(输入保持Db)
       输出电平.Text = 格式化Db(输出保持Db)
       限幅电平.Text = If(限幅保持Db <= 0.01F, "0.0 dB", $"-{限幅保持Db:0.0} dB")
       LFE电平.Text = 格式化Db(LFE保持Db)
       输入值标签.Text = 输入电平.Text
       输出值标签.Text = 输出电平.Text
       限幅值标签.Text = 限幅电平.Text
       LFE值标签.Text = LFE电平.Text
       削波标签.Text = $"削波计数 {电平.削波计数} · RMS {格式化Db(线性转Db(电平.输出Rms))}"
   End Sub

   ''' <summary>IAMF 声明响度。未激活或未声明时保持空值，不绘制假读数。</summary>
   Friend Sub 同步Iamf(信息 As 声航Iamf信息)
       Dim 原同步 = 正在同步
       正在同步 = True
       Try
           If 信息 Is Nothing OrElse Not 信息.可用 OrElse Not 信息.激活 Then
               Iamf状态标签.Text = "IAMF 未激活 · 归一化仅对 IAMF 音轨生效"
               Iamf响度标签.Text = "声明响度 —"
               Iamf峰值标签.Text = "峰值 —"
               Iamf归一化.Enabled = False
               Return
           End If
           Iamf状态标签.Text = $"IAMF · Mix Presentation {信息.呈现Id} · 内容 {信息.内容声道数} ch"
           If Not 信息.已声明响度 Then
               Iamf响度标签.Text = "声明响度：流未声明（Mix Presentation 无 LoudnessInfo）"
               Iamf峰值标签.Text = "峰值 —"
               Iamf归一化.Enabled = False
               Return
           End If
           If 信息.综合响度Lkfs > 0.5F Then
               Iamf响度标签.Text = $"声明响度异常（{信息.综合响度Lkfs:0.0} LUFS），不参与归一化"
               Iamf峰值标签.Text = "峰值 —"
               Iamf归一化.Enabled = False
               Return
           End If
           Dim 增量 = If(Math.Abs(信息.归一化增量Db) < 0.05F, "0.0 dB",
               $"{If(信息.归一化增量Db > 0, "+", "")}{信息.归一化增量Db:0.0} dB")
           Iamf响度标签.Text = $"声明综合响度 {信息.综合响度Lkfs:0.0} LUFS · 响度范围 {信息.响度范围Lu} LU · 当前增量 {增量}"
           Iamf峰值标签.Text = If(信息.有真峰值,
               $"数字峰值 {信息.数字峰值Dbfs:0.0} dBFS · 真峰值 {信息.真峰值Dbtp:0.0} dBTP",
               $"数字峰值 {信息.数字峰值Dbfs:0.0} dBFS · 真峰值未声明")
           Iamf归一化.Enabled = True
           Dim 目标 = 信息.归一化目标Lkfs
           Iamf归一化.SelectedIndex = If(目标 > -0.5F, 0,
               If(Math.Abs(目标 + 23.0F) < 0.5F, 1,
               If(Math.Abs(目标 + 24.0F) < 0.5F, 2,
               If(Math.Abs(目标 + 16.0F) < 0.5F, 3, 0))))
       Finally
           正在同步 = 原同步
       End Try
   End Sub

   ''' <summary>流声明的呈现列表；单呈现或未配置时禁用，不伪造选项。</summary>
   Friend Sub 同步Iamf呈现(列表 As IReadOnlyList(Of 声航Iamf呈现))
       Dim 原同步 = 正在同步
       正在同步 = True
       Try
           Iamf呈现标识.Clear()
           Iamf呈现.Items.Clear()
           If 列表 Is Nothing OrElse 列表.Count = 0 Then
               Iamf呈现.Items.Add("未检测到呈现")
               Iamf呈现.SelectedIndex = 0
               Iamf呈现.Enabled = False
               Return
           End If
           Dim 当前索引 = 0
           For Each 项 In 列表
               Iamf呈现标识.Add(项.标识)
               Iamf呈现.Items.Add($"呈现 {项.标识} · {项.元素数} 元素")
               If 项.当前 Then 当前索引 = Iamf呈现标识.Count - 1
           Next
           Iamf呈现.SelectedIndex = 当前索引
           Iamf呈现.Enabled = 列表.Count > 1
       Finally
           正在同步 = 原同步
       End Try
   End Sub

   Friend Sub 清零电平()
       输入保持Db = -120.0F
       输出保持Db = -120.0F
       限幅保持Db = 0.0F
       LFE保持Db = -120.0F
       输入电平.Value = 0
       输出电平.Value = 0
       限幅电平.Value = 0
       LFE电平.Value = 0
       输入电平.Text = "—"
       输出电平.Text = "—"
       限幅电平.Text = "—"
       LFE电平.Text = "—"
       输入值标签.Text = "—"
       输出值标签.Text = "—"
       限幅值标签.Text = "—"
       LFE值标签.Text = "—"
       削波标签.Text = "削波计数 0"
   End Sub

   Private Shared Function 保持(当前 As Single, 上次 As Single, 衰减Db As Single) As Single
       Return Math.Max(当前, 上次 - 衰减Db)
   End Function

   Private Shared Function 线性转Db(值 As Single) As Single
       If 值 <= 0.0000001F Then Return -120.0F
       Return CSng(20.0 * Math.Log10(值))
   End Function

   Private Shared Function Db到刻度(Db As Single) As Integer
       Return CInt(Math.Clamp((Math.Clamp(Db, -60.0F, 0.0F) + 60.0F) / 60.0F * 1000.0F, 0.0F, 1000.0F))
   End Function
   Private Shared Function 格式化Db(Db As Single) As String
       If Db <= -60.0F Then Return "-∞ dBFS"
       Return $"{Db:0.0} dBFS"
   End Function

   Private Sub 更新端点文案()
       Dim 引擎可用 = 当前能力 IsNot Nothing AndAlso 当前能力.可用
       Dim 可调 = 引擎可用
       恢复默认.Enabled = 可调
       预设.Enabled = 可调
       槽A按钮.Enabled = 可调
       槽B按钮.Enabled = 可调
        导入按钮.Enabled = 可调
        导出按钮.Enabled = 可调
        保存用户预设按钮.Enabled = 可调
        删除用户预设按钮.Enabled = 可调 AndAlso Not String.IsNullOrWhiteSpace(当前用户预设名称)
        If Not 引擎可用 Then
           端点标签.Text = "端点：当前内核不支持渲染参数"
           状态标签.Text = "旧内核没有渲染配置导出；本页只读。请更新 FFF.Native。"
           内容标签.Text = If(当前场景 Is Nothing, "当前内容：无活动空间场景", 内容标签.Text)
           SetControlsEnabled(False)
           Return
       End If
       Dim 端点 = If(当前能力.耳机, "耳机 / 双声道", "扬声器")
       If 当前能力.输出声道数 = 0UI OrElse 当前能力.采样率 = 0UI Then
           端点标签.Text = "端点：未连接（等待首个音频会话）"
       Else
           端点标签.Text = $"端点：{端点} · {当前能力.输出声道数} 声道 · {当前能力.采样率} Hz"
           If 当前能力.耳机 AndAlso 当前能力.渲染声道数 > 0 Then
               端点标签.Text &= $" · 渲染 {当前能力.渲染声道数} 声道"
           End If
       End If
       Dim 部分 As New List(Of String)
       If 当前能力.低音管理 Then 部分.Add("低音管理")
       If 当前能力.限幅 Then 部分.Add("峰值限幅")
       If 当前能力.HRTF Then 部分.Add("参数化 HRTF")
       If 当前能力.电平表 Then 部分.Add("真实电平")
       If 当前能力.响度 Then 部分.Add("空间引擎输出响度")
       If 当前能力.声床策略 Then 部分.Add("声床策略")
       If 当前能力.HOA Then 部分.Add("HOA")
       If 当前能力.对象宽度 Then 部分.Add("对象宽度")
       状态标签.Text = $"引擎可用：{String.Join(" / ", 部分)}。"
       SetControlsEnabled(True)
       主增益.Enabled = True
       声床策略.Enabled = 当前能力.声床策略
       HOA阶数.Enabled = 当前能力.HOA
       对象宽度.Enabled = 当前能力.对象宽度
       对象扩散.Enabled = 当前能力.对象扩散
       单声道检查.Enabled = 当前能力.单声道检查
       低音开关.Enabled = 当前能力.低音管理
       低音分频.Enabled = 当前能力.低音管理
       低音增益.Enabled = 当前能力.低音管理
       限幅开关.Enabled = 当前能力.限幅
       限幅阈值.Enabled = 当前能力.限幅
       限幅释放.Enabled = 当前能力.限幅
       For Each 项 In 滑条集合
           Dim 条 = CType(项.控件, LakeUI.ExcellentTrackBar)
           If 条 Is 头宽 OrElse 条 Is 耳高 OrElse 条 Is 双耳时差 OrElse
               条 Is 亮度 OrElse 条 Is 交叉馈送 Then
               条.Enabled = 当前能力.HRTF
               项.名称.Enabled = 当前能力.HRTF
           End If
       Next
       输入电平.Enabled = 当前能力.电平表
       输出电平.Enabled = 当前能力.电平表
       限幅电平.Enabled = 当前能力.电平表
       LFE电平.Enabled = 当前能力.电平表
       重置电平.Enabled = 当前能力.电平表
       瞬时响度.Enabled = 当前能力.响度
       短时响度.Enabled = 当前能力.响度
       综合响度.Enabled = 当前能力.响度
       范围响度.Enabled = 当前能力.响度
       重置响度.Enabled = 当前能力.响度
        更新扬声器可用性()
    End Sub

    Private Sub 更新扬声器可用性()
        Dim 有扬声器 = 当前能力 IsNot Nothing AndAlso 当前能力.可用 AndAlso 扬声器列表.Count > 0
       扬声器选择.Enabled = 有扬声器
       扬声器启用.Enabled = 有扬声器
       扬声器微调.Enabled = 有扬声器
       扬声器延迟.Enabled = 有扬声器
       扬声器低音送出.Enabled = 有扬声器
       扬声器低音电平.Enabled = 有扬声器
       应用扬声器.Enabled = 有扬声器
       重置扬声器.Enabled = 有扬声器
        更新测试按钮()
   End Sub

   Private Sub SetControlsEnabled(启用 As Boolean)
       主增益.Enabled = 启用
       声床策略.Enabled = 启用
       HOA阶数.Enabled = 启用
       对象宽度.Enabled = 启用
       对象扩散.Enabled = 启用
       单声道检查.Enabled = 启用
       低音开关.Enabled = 启用
       低音分频.Enabled = 启用
       低音增益.Enabled = 启用
       限幅开关.Enabled = 启用
       限幅阈值.Enabled = 启用
       限幅释放.Enabled = 启用
       For Each 项 In 滑条集合
           项.控件.Enabled = 启用
           项.名称.Enabled = 启用
       Next
       输入电平.Enabled = 启用
       输出电平.Enabled = 启用
       限幅电平.Enabled = 启用
       LFE电平.Enabled = 启用
       重置电平.Enabled = 启用
       瞬时响度.Enabled = 启用
       短时响度.Enabled = 启用
       综合响度.Enabled = 启用
       范围响度.Enabled = 启用
        重置响度.Enabled = 启用
        保存用户预设按钮.Enabled = 启用
        删除用户预设按钮.Enabled = 启用 AndAlso Not String.IsNullOrWhiteSpace(当前用户预设名称)
         If Not 启用 Then 更新扬声器可用性()
   End Sub
    ''' <summary>按 ModernPanel 的逻辑坐标摆放控件；滚动由 ModernPanel 自己处理。</summary>
    Private Sub 重新布局()
        If 页标题 Is Nothing Then Return
        SuspendLayout()
        Try
            Dim 边 = 边距
            Dim 宽 = Math.Max(600, ClientSize.Width - 边 * 2 - 10)
            页标题.Location = New Point(边, 18)
            恢复默认.Location = New Point(ClientSize.Width - 边 - 恢复默认.Width, 16)
            Dim 工具Y = 90
            导出按钮.Location = New Point(ClientSize.Width - 边 - 导出按钮.Width, 工具Y)
            导入按钮.Location = New Point(导出按钮.Left - 6 - 导入按钮.Width, 工具Y)
            删除用户预设按钮.Location = New Point(导入按钮.Left - 6 - 删除用户预设按钮.Width, 工具Y)
            保存用户预设按钮.Location = New Point(删除用户预设按钮.Left - 6 - 保存用户预设按钮.Width, 工具Y)
            槽B按钮.Location = New Point(保存用户预设按钮.Left - 8 - 槽B按钮.Width, 工具Y)
            槽A按钮.Location = New Point(槽B按钮.Left - 4 - 槽A按钮.Width, 工具Y)
            预设.Location = New Point(槽A按钮.Left - 8 - 132, 工具Y)
            预设.Size = New Size(132, 32)
            页说明.Location = New Point(边, 52)
            页说明.MaximumSize = New Size(宽, 0)
            端点标签.Location = New Point(边, 96)
            内容标签.Location = New Point(边, 118)
            Dim y = 150
            For Each 卡 In 卡片集合
                Dim 首行 = If(卡.开关 IsNot Nothing, 106, 74)
                Dim 内容高 As Integer = 0
                For Each 项 In 卡.项
                    内容高 += 项.高度
                Next
                卡.高度 = 首行 + 内容高 + 14
                卡.面板.Location = New Point(边, y)
                卡.面板.Size = New Size(宽, 卡.高度)
                卡.面板.SuspendLayout()
                Dim 卡宽 = 卡.面板.ClientSize.Width
                卡.标题.Location = New Point(18, 14)
                卡.说明.Location = New Point(18, 40)
                卡.说明.MaximumSize = New Size(Math.Max(0, 卡宽 - 36), 0)
                If 卡.开关 IsNot Nothing Then 卡.开关.Location = New Point(18, 68)
                Dim 行Y = 首行
                For Each 项 In 卡.项
                    If 项.名称 IsNot Nothing Then
                        项.名称.Location = New Point(18, 行Y + 9)
                        项.名称.Size = New Size(150, 26)
                    End If
                    Select Case 项.类型
                        Case 项类型.滑条
                            项.控件.Location = New Point(172, 行Y + 2)
                            项.控件.Size = New Size(Math.Max(180, 卡宽 - 192), 38)
                        Case 项类型.下拉
                            项.控件.Location = New Point(172, 行Y + 4)
                            项.控件.Size = New Size(Math.Max(180, 卡宽 - 192), 32)
                        Case 项类型.电平
                            项.控件.Location = New Point(120, 行Y + 5)
                            项.控件.Size = New Size(Math.Max(140, 卡宽 - 268), 30)
                            If 项.值标签 IsNot Nothing Then
                                项.值标签.Location = New Point(卡宽 - 18 - 118, 行Y + 7)
                                项.值标签.Size = New Size(118, 26)
                            End If
                        Case 项类型.开关
                            项.控件.Location = New Point(18, 行Y + 2)
                            项.控件.Size = New Size(卡宽 - 36, 32)
                        Case 项类型.文本
                            项.控件.Location = New Point(18, 行Y + 4)
                            项.控件.Size = New Size(卡宽 - 36, 22)
                        Case 项类型.按钮
                            Dim 按钮 = CType(项.控件, LakeUI.ModernButton)
                            按钮.Size = New Size(92, 30)
                            按钮.Location = New Point(卡宽 - 18 - 按钮.Width, 行Y + 4)
                    End Select
                    行Y += 项.高度
                Next
                卡.面板.ResumeLayout(False)
                y += 卡.高度 + 卡片间距
            Next
            状态标签.Location = New Point(边, y + 34)
            状态标签.MaximumSize = New Size(宽, 0)
            提示标签.Location = New Point(边, y + 62)
            提示标签.MaximumSize = New Size(宽, 0)
        Finally
            ResumeLayout(True)
        End Try
    End Sub
   Private Shared Function 钳制(值 As Single, 条 As LakeUI.ExcellentTrackBar) As Double
       Return Math.Clamp(CDbl(值), 条.Minimum, 条.Maximum)
   End Function
   Private Sub 导出配置()
       If 当前能力 Is Nothing OrElse Not 当前能力.可用 Then Return
       Using 对话框 As New SaveFileDialog()
           对话框.Filter = "声航渲染配置 (*.json)|*.json"
           对话框.FileName = "soundscape-render.json"
           对话框.Title = "导出渲染与监听配置"
           If 对话框.ShowDialog(FindForm()) <> DialogResult.OK Then Return
           Try
               File.WriteAllText(对话框.FileName,
                   JsonSerializer.Serialize(New 声航配置文件 With {
                       .渲染 = 当前配置.复制(),
                       .扬声器 = New List(Of 声航扬声器校准)(扬声器列表)
                   }, JSON选项), Encoding.UTF8)
               RaiseEvent 操作反馈($"已导出：{对话框.FileName}")
           Catch ex As Exception
               RaiseEvent 操作反馈($"导出失败：{ex.Message}")
           End Try
       End Using
   End Sub
   Private Sub 导入配置()
       If 当前能力 Is Nothing OrElse Not 当前能力.可用 Then Return
       Using 对话框 As New OpenFileDialog()
           对话框.Filter = "声航渲染配置 (*.json)|*.json"
           对话框.Title = "导入渲染与监听配置"
           If 对话框.ShowDialog(FindForm()) <> DialogResult.OK Then Return
           Try
               Dim 信息 As New FileInfo(对话框.FileName)
               If 信息.Length > 1024 * 1024 Then
                   RaiseEvent 操作反馈("导入失败：配置文件超过 1 MB。")
                   Return
               End If
               Dim 文本 = File.ReadAllText(对话框.FileName, Encoding.UTF8)
               Dim 文件 = 校验导入(文本)
               Dim 数量 = If(文件.扬声器?.Count, 0)
               Dim 提示 = $"渲染增益 {文件.渲染.主增益Db:0.0} dB，声床 {文件.渲染.声床策略}。是否提交渲染参数？"
               If 数量 > 0 Then 提示 &= vbCrLf & $"{数量} 项校准未绑定设备，仅保存为草稿。请核对实际线路后逐项应用。"
               If MessageBox.Show(FindForm(), 提示, "确认导入", MessageBoxButtons.YesNo,
                   MessageBoxIcon.Question, MessageBoxDefaultButton.Button2) <> DialogResult.Yes Then Return
               ' 模态窗口期间仍会刷新；在唯一一次写入前重新检查当前布局。
               校验目标(文件)
               If Not 应用配置(文件.渲染) Then Return
               If 数量 > 0 Then
                   For Each 项 In 文件.扬声器
                       草稿基线(项.标识) = 扬声器列表.First(Function(源) 源.标识 = 项.标识)
                       校准草稿(项.标识) = 项
                   Next
                   显示选中扬声器()
               End If
               RaiseEvent 操作反馈("渲染配置已提交。" & If(数量 > 0, $"{数量} 项校准为草稿，未写入设备。", ""))
           Catch ex As Exception
               RaiseEvent 操作反馈($"导入失败：{ex.Message}")
           End Try
       End Using
   End Sub

   Friend Function 校验导入(文本 As String) As 声航配置文件
       Using 文档 = JsonDocument.Parse(文本)
           Dim 根 = 文档.RootElement
           Dim 渲染节点 As JsonElement
           Dim 文件 As 声航配置文件
           If 根.TryGetProperty("渲染", 渲染节点) Then
               文件 = JsonSerializer.Deserialize(Of 声航配置文件)(文本, JSON选项)
           Else
               渲染节点 = 根
               文件 = New 声航配置文件 With {.渲染 = JsonSerializer.Deserialize(Of 声航渲染配置)(文本, JSON选项)}
           End If
           ' 两种旧格式均由 IncludeFields 完整导出；禁止缺字段时用默认值覆盖当前会话。
           If 文件.渲染 Is Nothing OrElse 渲染节点.GetPropertyCount() <> GetType(声航渲染配置).GetFields().Length OrElse
               JsonSerializer.Serialize(文件.渲染, JSON选项) <> JsonSerializer.Serialize(文件.渲染.已规范化(), JSON选项) Then
               Throw New InvalidDataException("渲染字段不完整或超出有效范围。")
           End If
           If 文件.扬声器 IsNot Nothing Then
               Dim 标识集合 As New HashSet(Of UInteger)()
               Dim 节点 = 根.GetProperty("扬声器")
               For 索引 As Integer = 0 To 文件.扬声器.Count - 1
                   Dim 项 = 文件.扬声器(索引)
                   If 项 Is Nothing OrElse 节点(索引).GetPropertyCount() <> GetType(声航扬声器校准).GetFields().Length OrElse
                       项.标识 = 0UI OrElse Not 标识集合.Add(项.标识) OrElse
                       Not 合法校准(项.微调Db, 扬声器微调) OrElse Not 合法校准(项.延迟Ms, 扬声器延迟) OrElse
                       Not 合法校准(项.低音送出Db, 扬声器低音电平) Then
                       Throw New InvalidDataException("校准字段缺失、越界或扬声器标识无效、重复。")
                   End If
               Next
           End If
           校验目标(文件)
           Return 文件
       End Using
   End Function

   Private Shared Function 合法校准(值 As Single, 条 As LakeUI.ExcellentTrackBar) As Boolean
       Return Single.IsFinite(值) AndAlso 值 >= 条.Minimum AndAlso 值 <= 条.Maximum
   End Function

   Private Sub 校验目标(文件 As 声航配置文件)
       If 当前能力 Is Nothing OrElse Not 当前能力.可用 OrElse
           (文件.渲染.声床策略 = 声航声床策略.双耳化 AndAlso Not 当前能力.耳机) OrElse
           (文件.渲染.声床策略 = 声航声床策略.关闭 AndAlso 当前能力.耳机) Then
           Throw New InvalidDataException("当前端点不支持该渲染策略。")
       End If
       If 文件.扬声器 Is Nothing Then Return
       For Each 项 In 文件.扬声器
           If Not 扬声器列表.Exists(Function(源) 源.标识 = 项.标识) Then Throw New InvalidDataException($"当前布局没有扬声器 {项.标识}。")
           If 校准草稿.ContainsKey(项.标识) Then Throw New InvalidDataException($"请先应用或取消扬声器 {项.标识} 的草稿。")
       Next
   End Sub

   <DesignerSerializationVisibility(DesignerSerializationVisibility.Hidden)>
   Friend ReadOnly Property 配置 As 声航渲染配置
       Get
           Return 当前配置.复制()
       End Get
   End Property

   Protected Overrides Sub Dispose(disposing As Boolean)
       If disposing AndAlso Not 已释放字体 Then
           已释放字体 = True
           标题字体.Dispose()
           卡片标题字体.Dispose()
           说明字体.Dispose()
           控件字体.Dispose()
           按钮字体.Dispose()
       End If
       MyBase.Dispose(disposing)
   End Sub
End Class
