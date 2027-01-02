Imports System.Diagnostics
Imports System.IO
Imports System.Globalization

''' <summary>
''' 在独立的最顶层 GPU 槽位中呈现播放器信息。调试信息固定在左上角，
''' 短时操作反馈固定在左下角；两者不参与字幕或弹幕的生命周期。
''' </summary>
Friend NotInheritable Class 播放器信息图层呈现器
    Implements IDisposable

    Private NotInheritable Class 操作消息
        Friend Sub New(文本值 As String, 颜色值 As UInteger, 到期时钟值 As Long, 操作键值 As String,
                       文本提供器值 As Func(Of String))
            文本 = 文本值 : 颜色 = 颜色值 : 到期时钟 = 到期时钟值 : 操作键 = 操作键值
            文本提供器 = 文本提供器值
        End Sub
        Friend ReadOnly 文本 As String
        Friend ReadOnly 颜色 As UInteger
        Friend ReadOnly 到期时钟 As Long
        Friend ReadOnly 操作键 As String
        Friend ReadOnly 文本提供器 As Func(Of String)
    End Class

    Private NotInheritable Class 文本段
        Friend Sub New(文本值 As String, 颜色值 As UInteger)
            文本 = If(文本值, String.Empty) : 颜色 = 颜色值
        End Sub
        Friend Property 文本 As String
        Friend ReadOnly 颜色 As UInteger
    End Class

    Private NotInheritable Class 信息行
        Friend Sub New(空隙前值 As Single, ParamArray 文本段值 As 文本段())
            空隙前 = 空隙前值 : 文本段 = 文本段值
        End Sub
        Friend ReadOnly 空隙前 As Single
        Friend ReadOnly 文本段 As 文本段()
    End Class

    Private Shared ReadOnly 全屏遮罩像素 As Byte() = {0, 0, 0, 160}
    Private Shared ReadOnly 消息背景像素 As Byte() = {0, 0, 0, 160}
    Private Const 标签颜色 As UInteger = &HFFE8E8E8UI
    Private Const 次要颜色 As UInteger = &HFFB8B8B8UI
    Private Const 青色 As UInteger = &HFF55E7EAUI
    Private Const 黄色 As UInteger = &HFFF0D35DUI
    Private Const 绿色 As UInteger = &HFF69DF8BUI
    Private Const 品红 As UInteger = &HFFFF62B0UI
    Private Const 蓝色 As UInteger = &HFF75A7FFUI
    Private Const 紫色 As UInteger = &HFFC58CFFUI
    Private Const 橙色 As UInteger = &HFFFFA85AUI
    ' 告警色：比橙色更偏红，与所有"普通信息"色（青/黄/绿/品红/蓝/紫/橙）都能区分，
    ' 避免用户把异常当成又一条常规读数。
    Private Const 告警色 As UInteger = &HFFFF6B6BUI
    Private Const 默认信息字体 As String = "Microsoft YaHei UI"
    Private Const 信息字号 As Single = 11.0F
    Private Const 文字阴影颜色 As UInteger = &H90000000UI
    Private Const 文字阴影偏移DIP As Single = 2.0F

    Private ReadOnly 画面控件 As 播放器画面控件
    Private ReadOnly 获取快照 As Func(Of 播放器快照)
    Private ReadOnly 获取媒体信息 As Func(Of 媒体信息)
    Private ReadOnly 获取媒体路径 As Func(Of String)
    Private ReadOnly 获取字幕 As Func(Of 外部字幕轨道)
    Private ReadOnly 获取弹幕 As Func(Of 弹幕资料库)
    Private ReadOnly 获取字幕状态 As Func(Of 定时文字状态)
    Private ReadOnly 获取弹幕状态 As Func(Of 定时文字状态)
    Private ReadOnly 获取WASAPI模式 As Func(Of WASAPI共享模式)
    Private ReadOnly 获取内容描述 As Func(Of String)
    ' 模块侧逐帧峰值（DLL 解锁后经裸导出回注；0 = 无）。
    Private ReadOnly 获取外部峰值 As Func(Of Single)
    Private ReadOnly 获取合成文本 As Func(Of String)
    Private ReadOnly 获取超分状态 As Func(Of String)
    Private ReadOnly 获取自动HDR状态 As Func(Of String)
    Private ReadOnly 获取直通文本 As Func(Of String)
    ' AI 实时字幕是否正在跑（worker 进程活着）。字幕行用它区分"真的没有字幕"
    ' 与"没有外挂字幕但 AI 在实时转写"——后者显示"未加载"是口径错误。
    Private ReadOnly 获取AI字幕状态 As Func(Of String)
    Private ReadOnly 获取蓝牙补偿 As Func(Of String)
    Private ReadOnly 获取渲染引擎 As Func(Of 播放器渲染引擎?)
    ' 当前实际解码所在的显卡名（自动选卡时由内核回报落点，宿主只负责改名）。
    ' 取不到就为空，视频行退回只显示"GPU"，绝不编造型号。
    Private ReadOnly 获取解码设备名称 As Func(Of String)
    Private ReadOnly 提交图层 As Action(Of Size, IReadOnlyList(Of 定时文字命令), ULong, Single)
    Private ReadOnly 刷新定时器 As LakeUI.PrecisionTimer
    Private ReadOnly 帧率采样定时器 As System.Windows.Forms.Timer
    Private 普通字体 As New Font(默认信息字体, 信息字号, FontStyle.Regular, GraphicsUnit.Point)
    Private 普通字体名称 As String = 默认信息字体
    Private 临时字号偏移磅值 As Single
    Private ReadOnly 原生宽度缓存 As New Dictionary(Of String, Single)(StringComparer.Ordinal)
    Private ReadOnly 文本测量格式 As StringFormat
    Private ReadOnly 操作消息列表 As New List(Of 操作消息)()
    Private ReadOnly 图层命令 As New List(Of 定时文字命令)(32)

    Private 调试可见 As Boolean
    Private 图层序号 As ULong
    Private 上次图层签名 As ULong
    Private 图层签名有效 As Boolean
    Private 上次视频帧次数 As ULong
    Private 上次总丢帧数 As ULong
    Private 上次帧率采样时钟 As Long
    Private 最近实际帧率 As Double
    Private 最近实时丢帧数 As ULong
    Private 上次播放位置 As TimeSpan
    Private 上次时间轴代次 As ULong
    Private 最近媒体速度 As Double = 1
    ' HDR 动态段：本流一旦确有动态元数据并应用，就保持「动态元数据已应用」显示；
    ' 换片/换流时重置，避免无新元数据的保持帧让状态字横跳。
    Private 粘滞动态媒体键 As String = String.Empty
    Private 粘滞动态已见过 As Boolean
    ' HDR 行静态锁存：规格/兼容位/回退位等不是逐帧量，打开后的第一次有效读数
    ' 取一次；原生动态 HDR（HDR10+ / Vivid / 2094-50）的源峰值另走下面的
    ' 动态槽随 UI 刷新更新，静态格式的源峰值在快照首帧尚未提交时是 0，不能
    ' 锁存一次就冻结，必须等快照报出有效值后持续跟上（静态峰值本身不变）。
    ' 键含请求色彩模式 —— 用户主动换档是合法变化，必须重新可见。
    Private 粘滞HDR键 As String = String.Empty
    Private 粘滞HDR已取 As Boolean
    Private 粘滞HDR规格枚举 As HDR格式 = HDR格式.SDR
    Private 粘滞HDR兼容位 As UInteger
    Private 粘滞HDR10Plus版本 As Integer = -1
    Private 粘滞源峰值 As UInteger
    ' 原生动态 HDR 的当前场景峰值：快照的源峰值在 HDR10+/Vivid/2094-50
    ' 下随元数据变化；动态无效时作废，回到静态锁存值。
    Private 粘滞逐帧源峰值 As UInteger
    Private 粘滞逐帧源峰值有效 As Boolean
    ' 外部模块的逐帧峰值（模块注入状态的末帧峰值）：与源峰值的“开流取一次”不同，
    ' 这一项点名要动态显示——启用位粘滞（见过一帧就固定走逐帧口径，无逐帧峰值
    ' 的帧保持末值不回跳），数值随 UI 刷新取泵最新发布；换片/换流时随动态键重置。
    Private 粘滞外部峰值已见过 As Boolean
    Private 粘滞外部峰值 As UInteger
    ' HDR 输出显示目标（HDR有效目标峰值尼特）：显示器能力（DXGI 查询）与峰值映射
    ' 档位的落地都晚于开流，开流瞬间常读到 0 或兜底值，所以单独走“迟到补取”。
    Private 粘滞目标有效 As Boolean
    Private 粘滞目标尼特 As UInteger
    Private 粘滞回退 As Boolean
    Private 已释放 As Boolean

    Friend Sub New(画面 As 播放器画面控件,
                   快照提供器 As Func(Of 播放器快照),
                   媒体信息提供器 As Func(Of 媒体信息),
                   媒体路径提供器 As Func(Of String),
                   字幕提供器 As Func(Of 外部字幕轨道),
                   弹幕提供器 As Func(Of 弹幕资料库),
                   字幕状态提供器 As Func(Of 定时文字状态),
                   弹幕状态提供器 As Func(Of 定时文字状态),
                   WASAPI模式提供器 As Func(Of WASAPI共享模式),
                   内容描述提供器 As Func(Of String),
                   外部峰值提供器 As Func(Of Single),
                   图层提交器 As Action(Of Size, IReadOnlyList(Of 定时文字命令), ULong, Single),
                   Optional 超分状态提供器 As Func(Of String) = Nothing,
                   Optional 自动HDR状态提供器 As Func(Of String) = Nothing,
                   Optional 合成文本提供器 As Func(Of String) = Nothing,
                   Optional AI字幕状态提供器 As Func(Of String) = Nothing,
                   Optional 直通文本提供器 As Func(Of String) = Nothing,
                   Optional 蓝牙补偿提供器 As Func(Of String) = Nothing,
                   Optional 渲染引擎提供器 As Func(Of 播放器渲染引擎?) = Nothing,
                   Optional 解码设备名提供器 As Func(Of String) = Nothing)
        ArgumentNullException.ThrowIfNull(画面)
        ArgumentNullException.ThrowIfNull(快照提供器)
        ArgumentNullException.ThrowIfNull(媒体信息提供器)
        ArgumentNullException.ThrowIfNull(媒体路径提供器)
        ArgumentNullException.ThrowIfNull(图层提交器)
        画面控件 = 画面
        获取快照 = 快照提供器 : 获取媒体信息 = 媒体信息提供器 : 获取媒体路径 = 媒体路径提供器
        获取字幕 = 字幕提供器 : 获取弹幕 = 弹幕提供器
        获取字幕状态 = 字幕状态提供器 : 获取弹幕状态 = 弹幕状态提供器
        获取WASAPI模式 = WASAPI模式提供器
        获取内容描述 = 内容描述提供器
        获取外部峰值 = 外部峰值提供器
        获取合成文本 = 合成文本提供器
        获取超分状态 = 超分状态提供器
        获取自动HDR状态 = 自动HDR状态提供器
        获取直通文本 = 直通文本提供器
        获取AI字幕状态 = AI字幕状态提供器
        获取蓝牙补偿 = 蓝牙补偿提供器
        获取渲染引擎 = 渲染引擎提供器
        获取解码设备名称 = 解码设备名提供器
        提交图层 = 图层提交器
        文本测量格式 = DirectCast(StringFormat.GenericTypographic.Clone(), StringFormat)
        文本测量格式.FormatFlags = 文本测量格式.FormatFlags Or
            StringFormatFlags.MeasureTrailingSpaces Or StringFormatFlags.NoWrap
        刷新定时器 = New LakeUI.PrecisionTimer With {.Interval = 200, .SynchronizingObject = 画面控件}
        AddHandler 刷新定时器.Tick, AddressOf 刷新定时器_Tick
        帧率采样定时器 = New System.Windows.Forms.Timer With {.Interval = 500}
        AddHandler 帧率采样定时器.Tick, AddressOf 帧率采样定时器_Tick
        帧率采样定时器.Start()
        AddHandler 画面控件.ClientSizeChanged, AddressOf 画面大小已变化
    End Sub

    Friend Function 切换调试信息() As Boolean
        If 已释放 Then Return False
        调试可见 = Not 调试可见
        If 调试可见 OrElse 操作消息列表.Count > 0 Then 刷新定时器.Start()
        提交当前内容()
        If Not 调试可见 AndAlso 操作消息列表.Count = 0 Then 刷新定时器.Stop()
        Return 调试可见
    End Function

    Friend ReadOnly Property 调试信息可见 As Boolean
        Get
            Return 调试可见 AndAlso Not 已释放
        End Get
    End Property

    Friend Sub 调整临时字号(滚轮格数 As Integer)
        If Not 调试信息可见 OrElse 滚轮格数 = 0 Then Return
        Dim 新偏移 = Math.Clamp(临时字号偏移磅值 + 滚轮格数 * 1.0F,
                                8.0F - 信息字号, 36.0F - 信息字号)
        If 新偏移 = 临时字号偏移磅值 Then Return
        临时字号偏移磅值 = 新偏移
        重建普通字体()
        原生宽度缓存.Clear()
        使内容失效()
    End Sub

    Friend Sub 应用全局字体(fontName As String)
        If 已释放 Then Return
        Dim 新字体名称 = 规范信息字体名称(fontName)
        Dim 新字体 = 创建信息字体(新字体名称, 普通字体, 信息字号 + 临时字号偏移磅值)
        If String.Equals(普通字体名称, 新字体名称, StringComparison.CurrentCultureIgnoreCase) AndAlso
           String.Equals(普通字体.Name, 新字体.Name,
                         StringComparison.CurrentCultureIgnoreCase) Then
            新字体.Dispose()
            Return
        End If

        Dim 旧字体 = 普通字体
        普通字体 = 新字体
        普通字体名称 = 新字体名称
        原生宽度缓存.Clear()
        旧字体.Dispose()
        使内容失效()
    End Sub

    Private Sub 重建普通字体()
        Dim 新字体 = 创建信息字体(普通字体名称, 普通字体, 信息字号 + 临时字号偏移磅值)
        Dim 旧字体 = 普通字体
        普通字体 = 新字体
        旧字体.Dispose()
    End Sub

    Friend Sub 显示操作信息(文本 As String, Optional 颜色 As UInteger = 黄色,
                          Optional 操作键 As String = Nothing,
                          Optional 文本提供器 As Func(Of String) = Nothing)
        If 已释放 OrElse String.IsNullOrWhiteSpace(文本) Then Return
        文本 = 文本.Trim()
        操作键 = If(String.IsNullOrWhiteSpace(操作键), Nothing, 操作键.Trim())
        Dim 到期 = Stopwatch.GetTimestamp() + CLng(3.6R * Stopwatch.Frequency)
        Dim 旧索引 = 操作消息列表.FindIndex(
            Function(x) If(操作键 IsNot Nothing,
                String.Equals(x.操作键, 操作键, StringComparison.Ordinal),
                x.操作键 Is Nothing AndAlso x.颜色 = 颜色 AndAlso
                    String.Equals(x.文本, 文本, StringComparison.Ordinal)))
        If 旧索引 >= 0 Then 操作消息列表.RemoveAt(旧索引)
        操作消息列表.Add(New 操作消息(文本, 颜色, 到期, 操作键, 文本提供器))
        While 操作消息列表.Count > 3
            操作消息列表.RemoveAt(0)
        End While
        刷新定时器.Start()
        提交当前内容()
    End Sub

    Friend Sub 使内容失效()
        If 已释放 Then Return
        图层签名有效 = False
        If 调试可见 OrElse 操作消息列表.Count > 0 Then 提交当前内容()
    End Sub

    Private Sub 刷新定时器_Tick(sender As Object, e As EventArgs)
        If 已释放 Then Return
        Dim 当前时钟 = Stopwatch.GetTimestamp()
        操作消息列表.RemoveAll(Function(x) x.到期时钟 <= 当前时钟)
        提交当前内容()
        If Not 调试可见 AndAlso 操作消息列表.Count = 0 Then 刷新定时器.Stop()
    End Sub

    Private Sub 帧率采样定时器_Tick(sender As Object, e As EventArgs)
        If 已释放 OrElse 调试可见 Then Return
        ' HUD 收起时也保留一条低频采样，暂停后再打开 HUD 仍能看到最近一次播放帧率。
        更新实际帧率(安全获取(获取快照))
    End Sub

    Private Sub 画面大小已变化(sender As Object, e As EventArgs)
        使内容失效()
    End Sub

    Private Sub 提交当前内容()
        Dim 画布 = 画面控件.ClientSize
        If 画布.Width <= 0 OrElse 画布.Height <= 0 Then Return
        图层命令.Clear()
        Using 图形 = 画面控件.CreateGraphics()
            Dim 快照 = 安全获取(获取快照)
            If 调试可见 Then
                更新实际帧率(快照)
                构建调试信息(图形, 画布, 快照)
            End If
            构建操作消息(图形, 画布)
        End Using

        Dim 签名 = 计算图层签名(画布, 图层命令)
        If 图层签名有效 AndAlso 签名 = 上次图层签名 Then Return
        上次图层签名 = 签名 : 图层签名有效 = True : 图层序号 += 1UL
        提交图层(画布, 图层命令, 图层序号, 10.0F)
    End Sub

    Private Sub 构建调试信息(图形 As Graphics, 画布 As Size, 快照 As 播放器快照)
        图层命令.Add(定时文字命令.创建位图(全屏遮罩像素, 1, 1, 4,
            New RectangleF(0, 0, 画布.Width, 画布.Height), 1UL))
        Dim DPI缩放 = Math.Max(0.5F, 画面控件.DeviceDpi / 96.0F)
        Dim 边距 = 16.0F * DPI缩放
        Dim 行高 = Math.Max(18.0F * DPI缩放, 普通字体.GetHeight(图形) + 3.0F * DPI缩放)
        Dim 信息宽度 = Math.Max(1.0F, 画布.Width - 边距 * 2.0F)
        Dim 信息 = 安全获取(获取媒体信息)
        Dim 媒体路径 = 安全获取(获取媒体路径)
        Dim 行 = 创建调试行(信息, 快照, 媒体路径)
        Dim y = 边距
        For Each 当前行 In 行
            y += 当前行.空隙前 * DPI缩放
            If y + 行高 > 画布.Height - 边距 Then Exit For
            添加左对齐行(图形, 当前行.文本段, y, 行高, 信息宽度, 边距,
                      画面控件.DeviceDpi)
            y += 行高
        Next
    End Sub

    Private Function 创建调试行(信息 As 媒体信息, 快照 As 播放器快照, 媒体路径 As String) As List(Of 信息行)
        Dim 结果 As New List(Of 信息行)(14)
        If 信息 Is Nothing OrElse 快照 Is Nothing Then
            结果.Add(New 信息行(0, New 文本段("尚未打开媒体", 次要颜色)))
            Return 结果
        End If

        Dim 视频 = 查找流(信息, 快照, "video")
        Dim 音频 = 查找流(信息, 快照, "audio")
        Dim 字幕 = 安全获取(获取字幕), 弹幕 = 安全获取(获取弹幕)
        Dim 字幕状态 = 安全获取(获取字幕状态), 弹幕状态 = 安全获取(获取弹幕状态)
        Dim 文件名 = 安全文件名(媒体路径)
        Dim 百分比 = If(快照.总时长 > TimeSpan.Zero,
                    Math.Clamp(快照.播放位置.TotalMilliseconds / 快照.总时长.TotalMilliseconds * 100.0R, 0, 100), 0)
        添加配对行如果有值(结果, "文件名：", 文件名, 黄色)
        Dim 时间戳 = 格式化时间(快照.播放位置)
        If 快照.已知总时长 AndAlso 快照.总时长 > TimeSpan.Zero Then
            时间戳 &= $" / {格式化时间(快照.总时长)} ({百分比:0}%)"
        End If
        结果.Add(配对行("时间戳：", 时间戳, 青色))
        添加配对行如果有值(结果, "文件异常：", 文件异常(快照), 告警色)

        If 视频 IsNot Nothing Then
            ' 硬解时写出"具体在哪张卡上解码"：内核回报的是打开路径真正落到的适配器
            ' （自动选卡、或主卡硬解失败后回退到另一张适配器，都可能与设置里挑的卡不同）。
            ' 名称来自设置页同一份 GPU 枚举（Interop\GPU解码设备枚举.vb）；查不到名字时
            ' 仍保留 "GPU" —— 不能因为认不出型号就把"正在硬解"这条事实丢掉。
            Dim 解码设备名 = If(快照.解码器 = 解码模式.GPU, 安全获取(获取解码设备名称), String.Empty)
            Dim 解码器 = If(快照.解码器 = 解码模式.GPU,
                        If(String.IsNullOrWhiteSpace(解码设备名), "GPU", 解码设备名.Trim()),
                        If(快照.解码器 = 解码模式.CPU, "CPU", String.Empty))
            Dim 编码 = If(String.IsNullOrWhiteSpace(视频.编码), String.Empty,
                        视频.编码.ToUpperInvariant())
            Dim 视频概要 = If(String.IsNullOrEmpty(编码), 解码器,
                           If(String.IsNullOrEmpty(解码器), 编码, $"{编码} - {解码器}"))
            添加配对行如果有值(结果, "视频：", 视频概要, 品红, 8)
            添加配对行如果有值(结果, "输入：", 视频输入(视频, 快照.视频实时比特率), 紫色)
            添加配对行如果有值(结果, "色彩：", 视频色彩(视频), 蓝色)
            ' 模块内容：P 档位（P5/P7 FEL/P8.1/P8.4/P10…）直接成为 HDR 基础规格，
            ' 其他注入文本不再进入精简 HDR 行；合成文本仍保留给模块契约与测试。
            Dim 内容描述 = 安全获取(获取内容描述)
            ' 粘滞窗口按 媒体路径|视频流 划界：跨过边界一律从头累计。
            ' 音频流不进键：换音轨不改变视频 HDR 状态，不该让动态/峰值段瞬间清零。
            Dim 粘滞键 = $"{媒体路径}|{快照.当前视频流}"
            If 粘滞键 <> 粘滞动态媒体键 Then
                粘滞动态媒体键 = 粘滞键
                粘滞动态已见过 = False
                粘滞外部峰值已见过 = False
                粘滞逐帧源峰值 = 0
                粘滞逐帧源峰值有效 = False
            End If
            ' “动态元数据已应用”按动态元数据是否生效判定，不绑定色调映射曲线：
            ' HDR10+（含无曲线的统计量元数据）只要动态元数据有效即算已应用；
            ' HDR Vivid 需要片内动态特性位确认真的应用；杜比等外部模块注入
            ' 走外部色彩变换路径时，同样视为动态元数据已应用。
            If 动态元数据已应用(快照.动态HDR元数据有效, 快照.动态色调映射特性,
                                 快照.HDR规格, 快照.HDR处理路径) Then
                粘滞动态已见过 = True
            ElseIf Not 快照.动态HDR元数据有效 Then
                ' 流级动态状态已回退为静态（例如 HDR10+ 保持超时），不能继续挂
                ' 粘滞的“已应用”；保持期内动态有效仍为真，不会因单帧缺 SEI 横跳。
                粘滞动态已见过 = False
            End If
            ' 外部峰值（模块回注）：>0 启用并跟随刷新；0 保持末值，-1 表示通路
            ' 停止，必须作废启用位，避免把静态旧值继续当实时逐帧峰值。
            Dim 外部峰值 = 安全获取(获取外部峰值)
            ' 上界防护放在取数之后、转换之前：安全获取 只管"读"这一步，转换在外面。
            ' NaN 本身是安全的（NaN 的比较恒为 False，不进分支），但 +Infinity 会穿过
            ' >0.5F 后在 CUInt 抛出 OverflowException，直接冲到图层绘制线程上。
            ' 100000 尼特远超任何真实读数量级，越界的按"无数据"处理（保持末值）。
            If 外部峰值 < 0F Then
                粘滞外部峰值已见过 = False
            ElseIf 外部峰值 > 0.5F AndAlso 外部峰值 < 100000F Then
                粘滞外部峰值已见过 = True
                粘滞外部峰值 = CUInt(Math.Round(外部峰值))
            End If
            ' HDR 基础规格/静态峰值：换片/换流/用户换档跨过键界才重取；
            ' 原生动态格式的当前峰值则在下方按快照持续刷新。
            Dim HDR键 = $"{媒体路径}|{快照.当前视频流}|{快照.请求色彩模式}"
            If HDR键 <> 粘滞HDR键 Then
                粘滞HDR键 = HDR键
                粘滞HDR已取 = False
                粘滞HDR10Plus版本 = -1
                粘滞HDR规格枚举 = HDR格式.SDR
                粘滞HDR兼容位 = 0UI
                粘滞源峰值 = 0UI
                粘滞目标有效 = False
                粘滞目标尼特 = 0UI
                粘滞回退 = False
            End If
            If Not 粘滞HDR已取 AndAlso (快照.是HDR源 OrElse 视频.是HDR) Then
                粘滞HDR已取 = True
                ' 快照还没应用新流 HDR 状态时可能读到 SDR；留 SDR 让下面的
                ' “SDR 可被任意非 SDR 快照纠正”分支在后续刷新里接住（别把
                ' 快照的 SDR 当成流规格写进去锁死）。
                If 快照.HDR规格 <> HDR格式.SDR Then
                    粘滞HDR规格枚举 = 快照.HDR规格
                    粘滞HDR兼容位 = 快照.兼容HDR规格
                End If
                粘滞回退 = 快照.HDR回退有效
            End If
            ' 帧级证据（首帧 Vivid / HDR10+ SEI）会把流规格从 HLG/HDR10 升为
            ' 更具体的动态格式；开流锁存可能撞上快照尚未应用新流 HDR 状态的
            ' 瞬间（读到 SDR），所以锁存值为 SDR 时允许被任何非 SDR 快照纠正，
            ' 其余只接受升为更具体的动态格式（单向升级，不随后续无 SEI 帧回退
            ' 到基础分类）。HDR10+ 版本在一次有效载荷后保持，避免无 SEI 的帧把
            ' "v1" 抹回裸 "HDR10+"。
            Dim 快照HDR规格 = 快照.HDR规格
            If HDR规格可采纳(粘滞HDR规格枚举, 快照HDR规格, 快照.动态HDR元数据有效) Then
                粘滞HDR规格枚举 = 快照HDR规格
                粘滞HDR兼容位 = 快照.兼容HDR规格
            End If
            Dim 动态版本 = 快照.动态HDR元数据应用版本
            If 快照HDR规格 = HDR格式.HDR10Plus AndAlso
               动态版本 >= 0 AndAlso 动态版本 < 255 Then
                粘滞HDR10Plus版本 = 动态版本
            End If
            ' 峰值：
            ' · 原生动态（HDR10+/Vivid/2094-50）：快照当前源峰值逐帧刷新（逐帧峰值）；
            '   HDR10+ SEI 通常按场景/变更帧下发，无新元数据的帧由内核保持上一份峰值。
            ' · 静态 HDR：快照源峰值在首帧提交前是 0（Close 清零、首帧提交才写入），
            '   不能开流锁存一次就冻结成 0；只要快照报出有效值就持续跟上（静态峰值
            '   本身不逐帧变化，读数稳定）。
            Dim 有原生动态峰值 = 原生动态峰值可用(粘滞HDR规格枚举, 快照.动态HDR元数据有效)
            Dim 快照源峰值有效 = 快照.源峰值尼特 > 0 AndAlso 快照.源峰值尼特 <= 10000UI
            If 有原生动态峰值 Then
                If 快照源峰值有效 Then
                    粘滞逐帧源峰值 = 快照.源峰值尼特
                    粘滞逐帧源峰值有效 = True
                End If
            Else
                粘滞逐帧源峰值有效 = False
                If 粘滞HDR已取 AndAlso 快照源峰值有效 Then
                    粘滞源峰值 = 快照.源峰值尼特
                End If
            End If
            ' 显示目标的迟到补取：显示器能力（DXGI 查询）与峰值映射档的落地都晚于
            ' 开流，开流一刻常读到无效或兜底读数 ⇒ 只补目标段：快照一旦报出有效
            ' 目标且与已锁存值不同，就升级（取到后照旧冻结；目标不是逐帧量，
            ' 内核侧只在真实显示/配置变化时改写它，不存在横跳输入）。
            If 快照.实际色彩模式 = 色彩输出模式.峰值映射HDR AndAlso
                快照.HDR有效目标峰值尼特 > 0 AndAlso
                (Not 粘滞目标有效 OrElse 粘滞目标尼特 <> 快照.HDR有效目标峰值尼特) Then
                粘滞目标有效 = True
                粘滞目标尼特 = 快照.HDR有效目标峰值尼特
            End If
            ' HDR 行：基础规格 + 动态状态 + 峰值（源峰值/逐帧峰值/模块峰值/显示目标）+ 回退。
            添加配对行如果有值(结果, "HDR：", 视频HDR(视频, 快照, 内容描述), 橙色)

            添加配对行如果有值(结果, "输出：", 视频输出(快照, 画面控件.ClientSize, 内容描述), 绿色)
            添加配对行如果有值(结果, "渲染：", 视频渲染(快照), 黄色)
            ' RTX 视频超分辨率与 RTX 自动 HDR（TrueHDR）各一行。这两行存在的理由相同：
            ' 内核逐帧跳过时**完全静默**（软解源没有 D3D11_BIND_DECODER、窗口没放大、
            ' 输出不是 10 位 HDR 契约……），用户能看到的只有"勾了但没效果"。
            ' 文本由 播放器会话 侧组好：判词（已激活/已启用 · 未生效）+ 一句人话，
            ' 这里只按判词着色——判词取自内核的 生效 字段，不是用户的勾选态。
            Dim 超分行 = 安全获取(获取超分状态)
            If 超分行 IsNot Nothing Then
                添加配对行如果有值(结果, "超分辨率：", 超分行, 判词颜色(超分行))
            End If
            Dim 自动HDR行 = 安全获取(获取自动HDR状态)
            If 自动HDR行 IsNot Nothing Then
                添加配对行如果有值(结果, "自动 HDR：", 自动HDR行, 判词颜色(自动HDR行))
            End If
        End If

        Dim 实际渲染引擎 = 安全获取(获取渲染引擎)
        If 视频 IsNot Nothing AndAlso 实际渲染引擎.HasValue Then
            添加配对行如果有值(结果, "渲染引擎：", If(实际渲染引擎.Value = 播放器渲染引擎.Direct3D12,
                "Direct3D 12", "Direct3D 11"), 绿色)
        End If

        If 音频 IsNot Nothing Then
            Dim WASAPI = 安全获取(获取WASAPI模式)
            Dim 编码 = If(String.IsNullOrWhiteSpace(音频.编码), String.Empty,
                        音频.编码.ToUpperInvariant())
            Dim 音频概要 = If(String.IsNullOrEmpty(编码), $"WASAPI {WASAPI}",
                           $"{编码} - WASAPI {WASAPI}")
            添加配对行如果有值(结果, "音频：", 音频概要, 品红, 8)
            ' IAMF 接管时编码名不代表声场，这里显示真实声道布局。
            添加配对行如果有值(结果, "声场：", 快照.IAMF描述, 青色)
            ' 只有外部床渲染生效时才显示这一行。
            If 快照.音频双耳渲染生效 Then
                添加配对行如果有值(结果, "双耳：", "HRTF 空间音频", 青色)
            End If
            ' 直通接管时显示模块注入的名称，缺席则不显示。
            Dim 直通行 = 安全获取(获取直通文本)
            If 直通行 IsNot Nothing Then
                添加配对行如果有值(结果, "直通：", 直通行, 青色)
            End If
            添加配对行如果有值(结果, "输入：", 音频输入(音频, 快照.音频实时比特率), 紫色)
            添加配对行如果有值(结果, "输出：", 音频输出(音频, 快照), 绿色)
        End If
        添加配对行如果有值(结果, "音频故障：", 音频健康度(快照), 告警色)
        If 音频 IsNot Nothing Then 添加配对行如果有值(结果, "蓝牙补偿：", 安全获取(获取蓝牙补偿), 青色)

        Dim AI状态 = 安全获取(获取AI字幕状态)
        Dim 字幕文本 = If(字幕 Is Nothing,
            If(String.IsNullOrWhiteSpace(AI状态), "未加载", AI状态),
            合并字段(
                字幕.格式.ToString().ToUpperInvariant(),
                $"总数量 {字幕条目数(字幕)}",
                If(字幕状态 Is Nothing, String.Empty, $"正在渲染 {字幕状态.命令数}"),
                $"延迟 {图层延迟(字幕状态)}", AI状态))
        Dim 弹幕文本 = If(弹幕 Is Nothing, "未加载", 合并字段(
            "哔哩哔哩 XML", $"总数量 {弹幕.数量}",
            If(弹幕状态 Is Nothing, String.Empty, $"正在渲染 {弹幕状态.命令数}"),
            $"延迟 {图层延迟(弹幕状态)}"))
        结果.Add(配对行("字幕：", 字幕文本, 青色, 8))
        结果.Add(配对行("弹幕：", 弹幕文本, 橙色))
        Return 结果
    End Function

    Private Sub 构建操作消息(图形 As Graphics, 画布 As Size)
        If 操作消息列表.Count = 0 Then Return
        Dim DPI缩放 = Math.Max(0.5F, 画面控件.DeviceDpi / 96.0F)
        Dim 边距 = 16.0F * DPI缩放
        Dim 水平内边距 = 12.0F * DPI缩放, 垂直内边距 = 7.0F * DPI缩放
        Dim 行高 = Math.Max(18.0F * DPI缩放, 普通字体.GetHeight(图形) + 2.0F * DPI缩放)
        Dim 背景宽度 = Math.Max(1.0F, 画布.Width - 边距 * 2.0F)
        Dim 最大文本宽度 = Math.Max(1.0F, 背景宽度 - 水平内边距 * 2.0F)
        Dim y = 画布.Height - 边距
        For index = 操作消息列表.Count - 1 To 0 Step -1
            Dim 消息 = 操作消息列表(index)
            Dim 当前文本 = If(消息.文本提供器 Is Nothing, 消息.文本, 安全获取(消息.文本提供器))
            If String.IsNullOrWhiteSpace(当前文本) Then Continue For
            Dim 文本 = 拟合文本(图形, 当前文本, 普通字体, 最大文本宽度)
            Dim 文本宽度 = 测量文本(图形, 文本, 普通字体)
            Dim 背景高度 = 行高 + 垂直内边距 * 2.0F
            ' Short operation messages keep a compact background; long text is
            ' fitted first and may grow to the existing full-width limit.
            Dim 当前背景宽度 = Math.Min(背景宽度,
                Math.Max(1.0F, 文本宽度 + 水平内边距 * 2.0F))
            y -= 背景高度
            图层命令.Add(定时文字命令.创建位图(消息背景像素, 1, 1, 4,
                New RectangleF(边距, y, 当前背景宽度, 背景高度), 2UL))
            图层命令.Add(创建文字命令(文本, 普通字体名称, 普通字体, 消息.颜色,
                New RectangleF(边距 + 水平内边距, y + 垂直内边距,
                               Math.Max(1.0F, 文本宽度 + 2.0F), 行高), 画面控件.DeviceDpi))
            y -= 6.0F * DPI缩放
        Next
    End Sub

    Private Sub 添加左对齐行(图形 As Graphics, 段 As 文本段(), y As Single, 行高 As Single,
                         最大宽度 As Single, 左边界 As Single, DPI As Integer)
        Dim 宽度(段.Length - 1) As Single
        Dim 总宽度 As Single
        For index = 0 To 段.Length - 1
            宽度(index) = 测量文本(图形, 段(index).文本, 普通字体)
            总宽度 += 宽度(index)
        Next
        If 总宽度 > 最大宽度 AndAlso 段.Length > 0 Then
            Dim 最后 = 段.Length - 1
            Dim 其他宽度 = 总宽度 - 宽度(最后)
            段(最后).文本 = 拟合文本(图形, 段(最后).文本, 普通字体, Math.Max(20.0F, 最大宽度 - 其他宽度))
            宽度(最后) = 测量文本(图形, 段(最后).文本, 普通字体)
        End If
        Dim x = 左边界
        For index = 0 To 段.Length - 1
            If String.IsNullOrEmpty(段(index).文本) Then Continue For
            图层命令.Add(创建文字命令(段(index).文本, 普通字体名称, 普通字体, 段(index).颜色,
                New RectangleF(x, y, Math.Max(1.0F, 宽度(index) + 2.0F), 行高), DPI))
            x += 宽度(index)
        Next
    End Sub

    Private Shared Function 创建文字命令(文本 As String, 字体名称 As String, 字体 As Font, 颜色 As UInteger,
                                      区域 As RectangleF, DPI As Integer) As 定时文字命令
        Dim 字号像素 = CSng(字体.SizeInPoints * Math.Max(1, DPI) / 72.0F)
        Dim 阴影偏移 = 文字阴影偏移DIP * Math.Max(1, DPI) / 96.0F
        Return 定时文字命令.创建文字(文本, 规范信息字体名称(字体名称), 字号像素, 区域, 颜色,
            &HFF000000UI, 0, 定时文字对齐.靠前, 定时文字对齐.靠前, 定时文字样式.无,
            阴影色ARGB:=文字阴影颜色, 阴影X偏移:=阴影偏移, 阴影Y偏移:=阴影偏移)
    End Function

    Private Shared Function 创建信息字体(fontName As String, 当前字体 As Font,
                                      Optional 字号磅值 As Single = 0) As Font
        Dim 字体名称 = 规范信息字体名称(fontName)
        Dim 实际字号 = If(字号磅值 > 0, 字号磅值, 当前字体.SizeInPoints)
        Try
            Return New Font(字体名称, 实际字号, 当前字体.Style, GraphicsUnit.Point)
        Catch
            Try
                Return New Font(默认信息字体, 实际字号, 当前字体.Style, GraphicsUnit.Point)
            Catch
                Return New Font(SystemFonts.DefaultFont.FontFamily, 实际字号, 当前字体.Style, GraphicsUnit.Point)
            End Try
        End Try
    End Function

    Private Shared Function 规范信息字体名称(fontName As String) As String
        Return If(String.IsNullOrWhiteSpace(fontName), 默认信息字体, fontName.Trim())
    End Function

    Private Shared Function 配对行(标签 As String, 值 As String, 值颜色 As UInteger,
                               Optional 空隙前 As Single = 0) As 信息行
        Return New 信息行(空隙前, New 文本段(标签, 标签颜色), New 文本段(值, 值颜色))
    End Function

    ''' <summary>RTX 两行判词的配色：未生效用告警色，已生效用绿色。</summary>
    Friend Shared Function 判词颜色(文本 As String) As UInteger
        If 文本.StartsWith("未生效", StringComparison.Ordinal) Then Return 告警色
        Return 绿色
    End Function

    Private Shared Sub 添加配对行如果有值(结果 As List(Of 信息行), 标签 As String,
                                      值 As String, 值颜色 As UInteger,
                                      Optional 空隙前 As Single = 0)
        If String.IsNullOrWhiteSpace(值) Then Return
        结果.Add(配对行(标签, 值, 值颜色, 空隙前))
    End Sub

    Private Shared Function 合并字段(ParamArray 字段 As String()) As String
        Dim 有效数量 = 0
        For Each 值 In 字段
            If String.IsNullOrWhiteSpace(值) Then Continue For
            字段(有效数量) = 值
            有效数量 += 1
        Next
        Return If(有效数量 = 0, String.Empty, String.Join("   ", 字段, 0, 有效数量))
    End Function

    Private Shared Function 查找流(信息 As 媒体信息, 快照 As 播放器快照, 类型 As String) As 媒体流信息
        If 信息 Is Nothing Then Return Nothing
        Dim 当前索引 = If(类型 = "video", 快照.当前视频流, 快照.当前音频流)
        Return 信息.流.FirstOrDefault(Function(x) x.类型.Equals(类型, StringComparison.OrdinalIgnoreCase) AndAlso
            (类型 <> "video" OrElse Not x.是封面图) AndAlso x.索引 = 当前索引)
    End Function

    Private Sub 更新实际帧率(快照 As 播放器快照)
        Dim 当前时钟 = Stopwatch.GetTimestamp()
        If 快照 Is Nothing Then
            上次视频帧次数 = 0UL : 上次总丢帧数 = 0UL
            上次帧率采样时钟 = 当前时钟 : 最近实际帧率 = 0 : 最近实时丢帧数 = 0
            上次播放位置 = TimeSpan.Zero : 上次时间轴代次 = 0UL : 最近媒体速度 = 1
            Return
        End If
        If 快照.状态 <> 播放状态.正在播放 Then
            ' 暂停或播放结束时保留最近一次播放帧率，别让“渲染”行突然少掉帧率项；
            ' 只有换片/跳转（时间轴代次变化）才清掉旧读数。
            If 快照.时间轴代次 <> 上次时间轴代次 Then 最近实际帧率 = 0
            上次视频帧次数 = 快照.已呈现视频帧数
            上次总丢帧数 = 计算总丢帧数(快照)
            上次帧率采样时钟 = 当前时钟 : 最近实时丢帧数 = 0
            上次播放位置 = 快照.播放位置
            上次时间轴代次 = 快照.时间轴代次
            最近媒体速度 = 1
            Return
        End If
        If 上次帧率采样时钟 = 0 OrElse 快照.时间轴代次 <> 上次时间轴代次 Then
            上次视频帧次数 = 快照.已呈现视频帧数
            上次总丢帧数 = 计算总丢帧数(快照)
            上次帧率采样时钟 = 当前时钟
            上次播放位置 = 快照.播放位置
            上次时间轴代次 = 快照.时间轴代次
            最近媒体速度 = 1
            Return
        End If
        Dim 已过秒数 = CDbl(当前时钟 - 上次帧率采样时钟) / Stopwatch.Frequency
        ' 首次打开 HUD 或换片后先给一个短采样窗口，尽快显示帧率；稳定后维持 0.85 秒窗口。
        If 已过秒数 < If(最近实际帧率 > 0, 0.85R, 0.25R) Then Return
        最近实际帧率 = If(快照.已呈现视频帧数 >= 上次视频帧次数,
            (快照.已呈现视频帧数 - 上次视频帧次数) / 已过秒数, 0)
        Dim 总丢帧 = 计算总丢帧数(快照)
        最近实时丢帧数 = If(总丢帧 >= 上次总丢帧数, 总丢帧 - 上次总丢帧数, 0UL)
        最近媒体速度 = Math.Max(0, (快照.播放位置 - 上次播放位置).TotalSeconds / 已过秒数)
        上次播放位置 = 快照.播放位置
        上次视频帧次数 = 快照.已呈现视频帧数
        上次总丢帧数 = 总丢帧
        上次帧率采样时钟 = 当前时钟
    End Sub

    Private Shared Function 视频输入(流 As 媒体流信息, 实时比特率 As ULong) As String
        Dim 格式 = If(String.IsNullOrWhiteSpace(流.解码表面像素格式), 流.像素格式, 流.解码表面像素格式)
        Return 合并字段(
            If(String.IsNullOrWhiteSpace(格式), String.Empty,
               $"格式 {格式.ToUpperInvariant()}"),
            If(流.宽度 > 0 AndAlso 流.高度 > 0, $"分辨率 {流.宽度}x{流.高度}", String.Empty),
            If(流.平均帧率 > 0, $"帧率 {流.平均帧率:0.###}fps", String.Empty),
            If(实时比特率 > 0, $"实时码率 {格式化比特率(实时比特率)}", String.Empty))
    End Function

    Private Shared Function 视频色彩(流 As 媒体流信息) As String
        ' 色度一行只写色度本身，值用标准写法（4:2:0 / 4:2:2 / 4:4:4）。
        ' 抽掉冒号会让读者以为是一个数字编号。
        Dim 采样 = If(流.色度抽样 Is Nothing, String.Empty, 流.色度抽样.Trim())
        ' 标准表述统一走 色彩表述 模块（Core\色彩表述.vb）：标签与媒体信息窗体
        ' 同口径（色彩标准/传输曲线/色彩矩阵/色彩范围）。声明值优先；声明缺席时
        ' 回退到内核实际应用的转换基础并标注来源 —— 元数据读不到不等于渲染器
        ' 没有色彩基础，整项消失会让读者误判为"没有在转换"。
        Dim 矩阵 = 色彩表述.色彩矩阵显示(流.色彩空间, 流.色彩空间应用, 流.色彩空间应用来源)
        Dim 标准 = 色彩表述.色彩标准显示(流.色彩原色, 流.色彩原色应用, 流.色彩原色应用来源)
        Dim 传输 = 色彩表述.传输曲线显示(流.色彩传递, 流.色彩传递应用, 流.色彩传递应用来源)
        Dim 范围 = 色彩表述.色彩范围显示(流.色彩范围, 流.色彩范围应用, 流.色彩范围应用来源)
        Return 合并字段(
            If(String.IsNullOrEmpty(采样), String.Empty, $"色度 {采样}"),
            If(String.IsNullOrEmpty(标准), String.Empty, $"色彩标准 {标准}"),
            If(String.IsNullOrEmpty(传输), String.Empty, $"传输曲线 {传输}"),
            If(String.IsNullOrEmpty(矩阵), String.Empty, $"色彩矩阵 {矩阵}"),
            If(String.IsNullOrEmpty(范围), String.Empty, $"色彩范围 {范围}"))
    End Function

    Private Shared Function 视频输出(快照 As 播放器快照, 输出大小 As Size,
                                      内容描述 As String) As String
        Dim 格式 = 视频输出格式(快照.视频输出位深度)
        Return 合并字段(
            If(String.IsNullOrEmpty(格式), String.Empty, $"格式 {格式}"),
            If(输出大小.Width > 0 AndAlso 输出大小.Height > 0,
               $"分辨率 {输出大小.Width}x{输出大小.Height}", String.Empty),
            $"色彩模式 {色彩模式文本(快照, 内容描述)}")
    End Function

    Private Function 视频HDR(流 As 媒体流信息, 快照 As 播放器快照,
                             内容描述 As String) As String
        ' 模块注入的档位（P5/P7 FEL/P8.1/P8.4/P10 等）；有档位时直接作为基础规格。
        Dim 等级 = If(String.IsNullOrWhiteSpace(内容描述), String.Empty, 内容描述.Trim())
        If Not 快照.是HDR源 AndAlso Not 流.是HDR AndAlso 等级.Length = 0 Then Return String.Empty
        If 快照.HDR规格 = HDR格式.SMPTE2094App5 Then 粘滞HDR规格枚举 = HDR格式.SMPTE2094App5
        Dim 基础规格 = HDR基础规格文本(粘滞HDR规格枚举, 粘滞HDR兼容位, 流.HDR格式, 等级)
        If 粘滞HDR规格枚举 = HDR格式.HDR10Plus AndAlso
           粘滞HDR10Plus版本 >= 0 AndAlso 粘滞HDR10Plus版本 < 255 Then
            基础规格 &= $" v{粘滞HDR10Plus版本}"
        End If
        Dim 动态 = If(粘滞动态已见过, "动态元数据已应用", String.Empty)
        ' 峰值段四类：静态源峰值、原生动态元数据的逐帧峰值、模块注入的逐帧峰值、
        ' HDR 输出色调映射的显示目标。原生动态格式的源峰值本身是逐帧口径，归逐帧峰值；
        ' 静态 HDR 与模块档位的兼容基底保留源峰值。
        Dim 原生动态 = 粘滞逐帧源峰值有效
        Dim 源峰值 As UInteger = 0UI
        If Not 原生动态 AndAlso 粘滞HDR已取 Then 源峰值 = 粘滞源峰值
        Dim 逐帧有效 = 原生动态 AndAlso 粘滞逐帧源峰值 > 0UI AndAlso 粘滞逐帧源峰值 <= 10000UI
        Dim 模块峰值有效 = 粘滞外部峰值已见过
        Dim 显示目标有效 = 粘滞目标有效 AndAlso 快照.实际色彩模式 = 色彩输出模式.峰值映射HDR
        Dim 峰值 = HDR峰值段(源峰值, 逐帧有效, 粘滞逐帧源峰值,
                             模块峰值有效, 粘滞外部峰值, 显示目标有效, 粘滞目标尼特)
        Dim 回退 = If(粘滞回退, "HDR fallback", String.Empty)
        Return HDR行文本(基础规格, 动态, 峰值, 回退)
    End Function

    ''' <summary>原生动态格式（HDR10+/HDR Vivid/2094-50）的峰值跟随快照刷新；
    ''' 静态 HDR 与外层模块路径不在这里取动态峰值。</summary>
    Friend Shared Function 原生动态峰值可用(规格 As HDR格式,
                                              动态有效 As Boolean) As Boolean
        If Not 动态有效 Then Return False
        Select Case 规格
            Case HDR格式.HDR10Plus, HDR格式.HDRVivid, HDR格式.SMPTE2094App5
                Return True
            Case Else
                Return False
        End Select
    End Function

    ''' <summary>动态元数据是否已应用：HDR10+ 等原生动态格式只要动态元数据
    ''' 有效即算已应用（不要求携带色调映射曲线）；HDR Vivid 需要片内动态
    ''' 特性位确认真的应用；杜比等外部模块注入生效时走外部色彩变换路径，
    ''' 同样算动态元数据已应用。</summary>
    Friend Shared Function 动态元数据已应用(动态有效 As Boolean,
                                              动态特性 As UInteger,
                                              HDR规格 As HDR格式,
                                              处理路径 As HDR处理路径) As Boolean
        If Not 动态有效 Then Return False
        If 处理路径 = HDR处理路径.外部色彩变换 Then Return True
        If HDR规格 <> HDR格式.HDRVivid Then Return True
        Return 动态特性 <> 0UI
    End Function

    ''' <summary>HDR 基础规格是否采纳快照的新分类：锁存到 SDR（快照尚未应用新流
    ''' HDR 状态的瞬间）时允许被任何非 SDR 快照纠正；其余只接受升为更具体的
    ''' 动态格式（HDR10+ / Vivid / 2094-50）。动态元数据已失效（保持超时
    ''' 退回静态）时允许回落基础 HDR10/HLG，防止流状态已经静态而 HUD 仍挂旧名。</summary>
    Friend Shared Function HDR规格可采纳(当前 As HDR格式, 快照规格 As HDR格式,
                                          Optional 动态有效 As Boolean = True) As Boolean
        If 快照规格 = HDR格式.SDR OrElse 快照规格 = 当前 Then Return False
        If 当前 = HDR格式.SDR Then Return True
        If Not 动态有效 Then
            Dim 当前是动态 = 当前 = HDR格式.HDR10Plus OrElse
                当前 = HDR格式.HDRVivid OrElse 当前 = HDR格式.SMPTE2094App5
            If 当前是动态 AndAlso
               (快照规格 = HDR格式.HDR10 OrElse 快照规格 = HDR格式.HLG) Then Return True
        End If
        Return 快照规格 = HDR格式.HDR10Plus OrElse
               快照规格 = HDR格式.HDRVivid OrElse
               快照规格 = HDR格式.SMPTE2094App5
    End Function

    ''' <summary>峰值段：静态源峰值、动态元数据的逐帧峰值、模块注入的逐帧峰值
    ''' 与 HDR 输出显示目标，各自有值才显示。</summary>
    Friend Shared Function HDR峰值段(源峰值尼特 As UInteger,
                                     逐帧峰值有效 As Boolean,
                                     逐帧峰值尼特 As UInteger,
                                     Optional 模块峰值有效 As Boolean = False,
                                     Optional 模块峰值尼特 As UInteger = 0UI,
                                     Optional 显示目标有效 As Boolean = False,
                                     Optional 显示目标尼特 As UInteger = 0UI) As String
        Dim 源段 = If(源峰值尼特 > 0UI AndAlso 源峰值尼特 <= 10000UI,
            $"源峰值 {源峰值尼特:0}尼特", String.Empty)
        Dim 逐帧段 = If(逐帧峰值有效 AndAlso 逐帧峰值尼特 > 0UI AndAlso 逐帧峰值尼特 <= 10000UI,
            $"逐帧峰值 {逐帧峰值尼特:0}尼特", String.Empty)
        Dim 模块段 = If(模块峰值有效 AndAlso 模块峰值尼特 > 0UI AndAlso 模块峰值尼特 <= 10000UI,
            $"模块峰值 {模块峰值尼特:0}尼特 逐帧", String.Empty)
        Dim 目标段 = If(显示目标有效 AndAlso 显示目标尼特 > 0UI AndAlso 显示目标尼特 <= 10000UI,
            $"显示目标 {显示目标尼特:0}尼特", String.Empty)
        Return 合并字段(源段, 逐帧段, 模块段, 目标段)
    End Function

    ''' <summary>HDR 行基础规格词：模块已给出 P 档位（P5/P7 FEL/P8.1/P8.4/P10…）时
    ''' 以 “HDR + 档位文本” 作为基础词（如 HDR P5、HDR P7 FEL）；无模块档位时按宿主基础规格显示。</summary>
    Friend Shared Function HDR基础规格文本(规格 As HDR格式, 兼容位 As UInteger,
                                            流HDR格式 As String, 模块内容 As String) As String
        Dim 模块档位 = If(String.IsNullOrWhiteSpace(模块内容), String.Empty, 模块内容.Trim())
        If 模块档位词(模块档位).Length > 0 Then Return "HDR " & 模块档位
        If 规格 = HDR格式.SMPTE2094App5 Then Return "Eclipsa Video"
        If 规格 <> HDR格式.SDR Then Return 规格显示文本(规格, 流HDR格式, 兼容位)
        Return 规格显示文本(HDR格式.SDR, 流HDR格式)
    End Function

    ''' <summary>HDR 行拼装：只保留规格、动态状态、峰值与必要的回退提示。</summary>
    Friend Shared Function HDR行文本(基础规格 As String, 动态 As String,
                                     峰值 As String, 回退 As String) As String
        Return 合并字段(基础规格, 动态, 峰值, 回退)
    End Function

    ''' <summary>HDR 行的规格词（2026-11-02 口径）：基础 HDR 用传输函数表述 ——
    ''' HDR10 ⇒ "HDR10 PQ"、HLG ⇒ "HDR HLG"；HDR10+/Vivid 保持注册名。枚举判不出的
    ''' （SDR/未知）回退媒体文本，且对常见的 "HDR10"/"HLG" 字样做同一映射。
    ''' 外部增强注入态不走这里 —— 模块的 "P…" 文本拼在 "HDR " 后（见 视频HDR）。</summary>
    Private Shared Function 规格显示文本(规格 As HDR格式, 媒体文本 As String,
                                          Optional 兼容位 As UInteger = 0UI) As String
        Select Case 规格
            Case HDR格式.HDR10 : Return "HDR10 PQ"
            Case HDR格式.HDR10Plus : Return "HDR10+ PQ"
            Case HDR格式.HLG : Return "HDR HLG"
            Case HDR格式.HDRVivid : Return If((兼容位 And 2UI) <> 0UI, "HDR Vivid HLG", "HDR Vivid PQ")
            Case HDR格式.SMPTE2094App5 : Return "Eclipsa Video"
            Case Else
                Select Case 媒体文本
                    Case "HDR10" : Return "HDR10 PQ"
                    Case "HLG" : Return "HDR HLG"
                    Case Else : Return 媒体文本
                End Select
        End Select
    End Function

    Private Function 视频渲染(快照 As 播放器快照) As String
        Return 合并字段(
            If(最近实际帧率 > 0, $"帧率 {最近实际帧率:0.00}fps", String.Empty),
            $"缓冲池 {快照.视频队列帧数}帧",
            $"实时丢帧 {最近实时丢帧数}",
            $"总丢帧 {计算总丢帧数(快照)}",
            解码跳帧文本(快照),
            If(最近媒体速度 < 0.95, $"媒体时钟 {最近媒体速度:0.00}x", String.Empty))
    End Function

    ''' <summary>把内核确认的解码跳帧档位并入“丢帧”一组，档位为 0 时不占位。</summary>
    Private Shared Function 解码跳帧文本(快照 As 播放器快照) As String
        Dim 档位 = 快照.解码跳帧档位
        If 档位 <= 0 Then Return String.Empty
        Dim 模式 = If(档位 = 1, "非参考帧", "仅关键帧")
        Return $"解码跳帧 {模式}（{解码跳帧原因文本(快照.解码跳帧原因)}）"
    End Function

    Private Shared Function 解码跳帧原因文本(原因 As Integer) As String
        Select Case 原因
            Case 1 : Return "解码瓶颈"
            Case 2 : Return "呈现瓶颈"
            Case 3 : Return "解码+呈现瓶颈"
            Case Else : Return "压力确认"
        End Select
    End Function

    Private Shared Function 计算总丢帧数(快照 As 播放器快照) As ULong
        If ULong.MaxValue - 快照.已丢弃视频帧数 < 快照.已合并视频帧数 Then Return ULong.MaxValue
        Return 快照.已丢弃视频帧数 + 快照.已合并视频帧数
    End Function

    Private Shared Function 音频输入(流 As 媒体流信息, 实时比特率 As ULong) As String
        ' 编码名打头（AAC/OPUS/EAC3…）：输入行的身份来自编码，采样/声道是它的属性。
        Dim 编码 = If(String.IsNullOrWhiteSpace(流.编码), String.Empty, 流.编码.ToUpperInvariant())
        Dim 位深 = 音频采样格式化.输入位深(流)
        ' 声道数带布局（5.1 / 7.1.4 / 6.1…，FFmpeg 布局描述原样）；mono/stereo
        ' 不加——声道数 1/2 已经说明，括号只服务多声道布局这层信息。
        Dim 声道 As String = String.Empty
        If 流.声道数 > 0 Then
            声道 = $"声道数 {流.声道数}"
            Dim 布局 = 流.声道布局
            If Not String.IsNullOrWhiteSpace(布局) AndAlso 布局 <> "mono" AndAlso 布局 <> "stereo" Then
                声道 &= $"（{布局}）"
            End If
        End If
        Return 合并字段(
            编码,
            If(流.采样率 > 0, $"采样 {流.采样率}Hz", String.Empty),
            If(位深.Length > 0, "位深 " & 位深, String.Empty),
            声道,
            If(实时比特率 > 0, $"实时码率 {格式化比特率(实时比特率)}", String.Empty))
    End Function

    Private Shared Function 音频输出(流 As 媒体流信息, 快照 As 播放器快照) As String
        Dim 采样率 = If(流.输出采样率 > 0, 流.输出采样率, 流.采样率)
        Dim 声道 = If(流.输出声道数 > 0, 流.输出声道数, 流.声道数)
        Dim 位深 = If(流.输出有效采样位数 > 0, 流.输出有效采样位数, 流.输出采样位数)
        Dim 格式 = If(流.输出浮点, "FLOAT PCM", "PCM")
        Dim 有输出格式 = 流.输出浮点 OrElse 流.输出采样位数 > 0 OrElse
                       流.输出有效采样位数 > 0 OrElse 流.输出采样率 > 0 OrElse
                       流.输出声道数 > 0 OrElse 采样率 > 0 OrElse 声道 > 0
        Return 合并字段(
            If(有输出格式, 格式, String.Empty),
            If(采样率 > 0, $"采样 {采样率}Hz", String.Empty),
            If(位深 > 0, $"位深 {位深}bit", String.Empty),
            If(声道 > 0, $"声道数 {声道}", String.Empty),
            $"缓冲区 {快照.音频缓冲时长.TotalMilliseconds:0}ms")
    End Function

    ''' <summary>音频健康度：只在异常时返回非空，正常播放不占一行。</summary>
    Private Shared Function 文件异常(快照 As 播放器快照) As String
        Dim 问题 As New List(Of String)
        If 快照.传入数据包异常 > 0 Then 问题.Add($"传入数据包异常 {快照.传入数据包异常}")
        If 快照.时间戳异常 > 0 Then 问题.Add($"时间戳异常 {快照.时间戳异常}")
        If 快照.读取过慢 > 0 Then 问题.Add($"读取速度太慢 {快照.读取过慢}")
        If 快照.读取错误 > 0 Then 问题.Add($"读取错误 {快照.读取错误}")
        If 快照.解码错误 > 0 Then 问题.Add($"解码错误 {快照.解码错误}")
        If 快照.数据未写入 > 0 Then 问题.Add($"数据未写入 {快照.数据未写入}")
        If 快照.等待文件写入 Then 问题.Add("等待文件写入")
        Return 合并字段(问题.ToArray())
    End Function

    Private Shared Function 音频健康度(快照 As 播放器快照) As String
        If 快照 Is Nothing Then Return String.Empty
        Dim 问题 As New List(Of String)
        If 快照.音频故障次数 > 0 Then 问题.Add($"故障 {快照.音频故障次数}")
        If 快照.音频欠载次数 > 0 Then 问题.Add($"欠载 {快照.音频欠载次数}")
        If 快照.音频不连续次数 > 0 Then 问题.Add($"不连续 {快照.音频不连续次数}")
        If 快照.音频时间戳抖动帧数 > 0 Then 问题.Add($"抖动 {快照.音频时间戳抖动帧数}")
        If 快照.音频插入静音帧数 > 0 Then 问题.Add($"补静音 {快照.音频插入静音帧数}")
        If 快照.音频丢弃重叠帧数 > 0 Then 问题.Add($"丢重叠 {快照.音频丢弃重叠帧数}")
        If 快照.音频拒绝帧数 > 0 Then 问题.Add($"拒绝 {快照.音频拒绝帧数}")
        If 问题.Count = 0 Then Return String.Empty
        Return 合并字段(问题.ToArray())
    End Function

    Private Shared Function 图层延迟(状态 As 定时文字状态) As String
        If 状态 Is Nothing OrElse 状态.已提交序号 <= 状态.已绘制序号 Then Return "<1ms"
        Return $"{(状态.已提交序号 - 状态.已绘制序号) * 1000.0R / 60.0R:F1}ms"
    End Function

    Private Shared Function 字幕条目数(字幕 As 外部字幕轨道) As String
        Return If(字幕.条目数 >= 0, 字幕.条目数.ToString(), "按需解码")
    End Function

    Private Shared Function 格式化比特率(值 As Long) As String
        If 值 <= 0 Then Return String.Empty
        If 值 >= 1_000_000 Then Return $"{值 / 1_000_000.0R:0.##} Mbps"
        Return $"{值 / 1000.0R:0.##} kbps"
    End Function

    Private Shared Function 格式化比特率(值 As ULong) As String
        If 值 = 0 Then Return String.Empty
        If 值 >= 1_000_000UL Then Return $"{值 / 1_000_000.0R:0.##} Mbps"
        Return $"{值 / 1000.0R:0.##} kbps"
    End Function

    Private Shared Function 格式化时间(值 As TimeSpan) As String
        If 值 < TimeSpan.Zero Then 值 = TimeSpan.Zero
        Return $"{CInt(Math.Floor(值.TotalHours)):00}:{值.Minutes:00}:{值.Seconds:00}"
    End Function

    ''' <summary>从模块内容描述中取档位词（P5 / P7 / P8.1 / P8.4 / P10…）；
    ''' 仅解析模块给出的首段标签，不做 profile 位推断。</summary>
    Friend Shared Function 模块档位词(内容 As String) As String
        If String.IsNullOrWhiteSpace(内容) Then Return String.Empty
        Dim 文本 = 内容.Trim()
        If 文本.Length < 2 OrElse (文本(0) <> "P"c AndAlso 文本(0) <> "p"c) Then Return String.Empty
        Dim 结束 = 1
        While 结束 < 文本.Length AndAlso
            (Char.IsDigit(文本(结束)) OrElse 文本(结束) = "."c)
            结束 += 1
        End While
        If 结束 = 1 Then Return String.Empty
        Return 文本.Substring(0, 结束).ToUpperInvariant()
    End Function

    ''' <summary>P5 没有 SDR 基底；模块已识别为 P5 时，输出色彩模式不能再标 (SDR 源)。</summary>
    Friend Shared Function 视为HDR源(快照是HDR源 As Boolean, 内容 As String) As Boolean
        Return 快照是HDR源 OrElse 模块档位词(内容) = "P5"
    End Function

    Private Shared Function 色彩模式文本(快照 As 播放器快照, 内容描述 As String) As String
        Dim 有效HDR源 = 视为HDR源(快照.是HDR源, 内容描述)
        Dim 档位 = 模块档位词(内容描述)
        Select Case 快照.实际色彩模式
            Case 色彩输出模式.峰值映射HDR
                ' SDR 源现在也会被放到这条链上（默认策略：位深 >8 优先 16bit scRGB），
                ' 所以"真实高亮"必须按**源**说话——把高位深 SDR 报成 HDR 是假陈述。
                If 有效HDR源 Then
                    Dim 规格 = If(快照.是HDR源,
                        规格显示文本(快照.HDR规格, "HDR", 快照.兼容HDR规格),
                        If(档位.Length > 0, 档位, "HDR"))
                    Return $"{规格} 真实高亮"
                End If
                Return "scRGB 高位深（SDR 源）"
            Case 色彩输出模式.原始HDR按SDR呈现 : Return "原始 HDR 灰"
            Case Else : Return If(有效HDR源, "映射 SDR", "SDR")
        End Select
    End Function

    ' 色彩范围/色彩标准/传输曲线/色彩矩阵的标准表述统一在 色彩表述 模块
    ' （Core\色彩表述.vb）：信息图层与媒体信息窗体共用一份映射，口径不漂移。

    Private Shared Function 视频输出格式(位深 As Integer) As String
        Select Case 位深
            Case 8 : Return "BGRA8 (8bit)"
            Case 10 : Return "RGB10A2 (10bit)"
            Case 16 : Return "scRGB FP16 (16bit)"
            Case Else : Return String.Empty
        End Select
    End Function

    Private Function 测量文本(图形 As Graphics, 文本 As String, 字体 As Font) As Single
        If String.IsNullOrEmpty(文本) Then Return 0
        ' The command is rendered by DirectWrite. Measure with the same native
        ' font-variant resolver so names such as "MiSans Medium" cannot be
        ' narrower in GDI+ than the glyph run finally drawn.
        Dim 原生字号 = CSng(字体.SizeInPoints * Math.Max(1, 画面控件.DeviceDpi) / 72.0F)
        Dim 缓存键 = String.Concat(普通字体名称, ChrW(0), 文本, ChrW(0),
                                  BitConverter.SingleToUInt32Bits(原生字号).ToString("X8", CultureInfo.InvariantCulture))
        Dim 缓存宽度 As Single
        If 原生宽度缓存.TryGetValue(缓存键, 缓存宽度) Then Return 缓存宽度
        Dim 原生宽度 As Single = 0
        If Single.IsFinite(原生字号) AndAlso 原生字号 > 0 AndAlso
            播放器原生接口.FFF3FP_MeasureTimedTextWidth(
                文本, 普通字体名称, 原生字号, 原生定时文字标志.无, 原生宽度) = 原生播放器结果.成功 AndAlso
            Single.IsFinite(原生宽度) AndAlso 原生宽度 >= 0 Then
            If 原生宽度缓存.Count >= 512 Then 原生宽度缓存.Remove(原生宽度缓存.Keys.First())
            原生宽度缓存(缓存键) = 原生宽度
            Return 原生宽度
        End If
        Return 图形.MeasureString(文本, 字体, Integer.MaxValue, 文本测量格式).Width
    End Function

    Private Function 拟合文本(图形 As Graphics, 文本 As String, 字体 As Font, 最大宽度 As Single) As String
        If String.IsNullOrEmpty(文本) OrElse 测量文本(图形, 文本, 字体) <= 最大宽度 Then Return 文本
        Const 省略号 = "..."
        Dim 低 = 0, 高 = 文本.Length
        While 低 < 高
            Dim 中 = (低 + 高 + 1) \ 2
            If 测量文本(图形, String.Concat(文本.AsSpan(0, 中), 省略号), 字体) <= 最大宽度 Then
                低 = 中
            Else
                高 = 中 - 1
            End If
        End While
        Return String.Concat(文本.AsSpan(0, 低), 省略号)
    End Function

    Private Shared Function 安全获取(Of T)(提供器 As Func(Of T)) As T
        If 提供器 Is Nothing Then Return Nothing
        Try
            Return 提供器()
        Catch
            Return Nothing
        End Try
    End Function

    Private Shared Function 安全文件名(路径 As String) As String
        If String.IsNullOrWhiteSpace(路径) Then Return String.Empty
        Try
            Return Path.GetFileName(路径)
        Catch
            Return 路径
        End Try
    End Function

    Private Shared Function 计算图层签名(画布 As Size, 命令 As IReadOnlyList(Of 定时文字命令)) As ULong
        Dim 哈希 As ULong = &HCBF29CE484222325UL
        混合(哈希, CULng(CUInt(画布.Width))) : 混合(哈希, CULng(CUInt(画布.Height)))
        混合(哈希, CULng(命令.Count))
        For Each 项 In 命令
            混合(哈希, If(项.是位图, 1UL, 0UL))
            混合(哈希, BitConverter.SingleToUInt32Bits(项.X))
            混合(哈希, BitConverter.SingleToUInt32Bits(项.Y))
            混合(哈希, BitConverter.SingleToUInt32Bits(项.宽度))
            混合(哈希, BitConverter.SingleToUInt32Bits(项.高度))
            混合(哈希, 项.前景色ARGB) : 混合(哈希, CULng(项.样式))
            混合(哈希, 项.阴影色ARGB)
            混合(哈希, BitConverter.SingleToUInt32Bits(项.阴影X偏移))
            混合(哈希, BitConverter.SingleToUInt32Bits(项.阴影Y偏移))
            For Each 字符 In 项.文本
                混合(哈希, CULng(AscW(字符) And &HFFFF&))
            Next
        Next
        Return 哈希
    End Function

    Private Shared Sub 混合(ByRef 哈希 As ULong, 值 As ULong)
        哈希 = Numerics.BitOperations.RotateLeft(哈希, 7) Xor 值
    End Sub

    Public Sub 释放() Implements IDisposable.Dispose
        If 已释放 Then Return
        已释放 = True
        刷新定时器.Stop()
        RemoveHandler 刷新定时器.Tick, AddressOf 刷新定时器_Tick
        帧率采样定时器.Stop()
        RemoveHandler 帧率采样定时器.Tick, AddressOf 帧率采样定时器_Tick
        RemoveHandler 画面控件.ClientSizeChanged, AddressOf 画面大小已变化
        操作消息列表.Clear() : 图层命令.Clear() : 图层序号 += 1UL
        Try
            Dim 画布 = New Size(Math.Max(1, 画面控件.ClientSize.Width), Math.Max(1, 画面控件.ClientSize.Height))
            提交图层(画布, Array.Empty(Of 定时文字命令)(), 图层序号, 10.0F)
        Catch
        End Try
        刷新定时器.Dispose() : 帧率采样定时器.Dispose()
        文本测量格式.Dispose() : 普通字体.Dispose()
        GC.SuppressFinalize(Me)
    End Sub
End Class
