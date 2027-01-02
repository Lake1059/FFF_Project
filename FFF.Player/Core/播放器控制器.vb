Imports System.IO
Imports System.Runtime.InteropServices
Imports System.Text.Json
Imports System.Threading
Imports System.Threading.Tasks

''' <summary>
''' 管理原生播放器会话的完整生命周期，以及所有与媒体状态相关的操作。
''' 窗体不直接持有 <see cref="播放器会话"/>，以免界面代码参与资源释放和异步切换。
''' </summary>
Public NotInheritable Class 播放器控制器
    Implements IDisposable

    ' HDR→SDR 的目标参考白：BT.2408 的 203 nit（漫反射白），不是面板峰值。
    ' 启动后 Form1 会立刻用设置里的值覆盖它，这里只保证「没有设置时」也是规范值。
    Private Const 默认SDR峰值尼特 As Single = 203.0F
    Private 当前SDR峰值尼特 As Single = 默认SDR峰值尼特
    Private 当前HDR输出峰值尼特 As Single = 0.0F
    Private Const SDR纸白尼特 As Single = 203.0F
    Friend Const 字幕来源AI As Integer = -3
    Friend Const 字幕来源关闭 As Integer = -2
    Friend Const 字幕来源外部 As Integer = -1

    Private ReadOnly 输出窗口提供器 As Func(Of IntPtr)
    Private ReadOnly 事件同步上下文 As SynchronizationContext
    Private ReadOnly 会话操作锁 As New SemaphoreSlim(1, 1)

    Private 会话 As 播放器会话
    Private 会话操作取消 As CancellationTokenSource
    Private 字幕加载取消 As CancellationTokenSource
    Private 外部音频加载取消 As CancellationTokenSource
    Private 弹幕加载取消 As CancellationTokenSource
    Private 歌词加载取消 As CancellationTokenSource
    Private 当前字幕轨道 As 外部字幕轨道
    Private 已导入外部字幕 As 外部字幕轨道
    Private 外部字幕候选快照 As 外部字幕候选() = Array.Empty(Of 外部字幕候选)()
    Private 当前内嵌字幕 As 外部字幕轨道
    Private 当前字幕来源索引 As Integer = 字幕来源关闭
    ' 快照被内核按 ABI 拒绝时，过去一律静默返回默认值，界面就显示『尚未打开媒体』——
    ' 一次真实的合同违约被读成『健康但没片子』。这里只把那一类失败说出来，
    ' 并且一个会话内只报一次，避免每次刷新都弹。
    Private 已报告接口拒绝 As Boolean
    Private 当前弹幕资料库 As 弹幕资料库
    Private 当前歌词资料 As LRC歌词资料
    Private 当前媒体是纯音频 As Boolean
    Private 当前音乐包含封面 As Boolean
    Private 当前文件路径 As String = String.Empty
    Private 最后打开文件路径 As String = String.Empty
    Private 当前解码器 As 解码模式 = 解码模式.CPU
    Private 当前会话解码器配置 As 解码模式 = 解码模式.CPU
    Private 当前会话性能选项 As 播放性能选项
    Private 用户解码器偏好 As 解码模式 = 解码模式.CPU
    ' 自动 HDR 偏好由设置初始化；显示器能力仍由内核判断。手动三档切换保留会话偏好。
    Private 当前色彩输出 As 色彩输出模式 = 色彩输出模式.峰值映射HDR
    Private HDR色彩输出偏好 As 色彩输出模式 = 色彩输出模式.峰值映射HDR
    Private HDR模式已手动选择 As Boolean
    ' 只有用户手动选了真实HDR才弹"强制开启"确认框；开机默认请求被内核降级时
    ' 只走非模态提示，否则 SDR 屏上每次打开都会多一个没人要求的模态框。
    Private 用户请求过HDR As Boolean
    Private 强制HDR输出 As Boolean
    Private 当前WASAPI模式 As WASAPI共享模式 = WASAPI共享模式.共享
    ' 蓝牙补偿是会话级偏好：新会话先归零，只有实际改变时才下发，避免每次打开都触发一次
    ' 无意义的 re-seek。失败时不记账，等下一轮轮询/打开完成再试。
    Private 上次蓝牙补偿100纳秒 As Long = Long.MinValue
    Private 蓝牙补偿信息行 As String = String.Empty
    ' 解码设备名缓存：键 = 内核回报的 DXGI 索引。信息层每 200ms 刷一次，
    ' 不能每刷都建一次 DXGI 工厂（枚举适配器要实例化 IDXGIFactory1）。
    ' 初值 -2 是"还没有键"，与合法的 -1（软解/未知）以及 >=0 的索引都不同。
    Private 解码设备缓存索引 As Integer = -2
    Private 解码设备缓存名称 As String = String.Empty

    Friend Function 实际渲染引擎() As 播放器渲染引擎?
        Return 安全读取会话(Function(目标) 目标.实际渲染引擎())
    End Function

    ''' <summary>信息层"视频"行的解码设备名：内核当前实际解码所在的显卡。
    ''' <para>自动选卡（设置未指定设备）与手动指定都以内核回报为准：打开路径会按
    ''' 候选计划在主卡之外再试其它适配器，最终落到哪张只有内核知道。</para>
    ''' <para>名称复用设置页的同一份 GPU 枚举（<see cref="GPU解码设备.按索引名称"/>），
    ''' 并按索引缓存，避免每 200ms 重建 DXGI 工厂。取不到（软解 / 旧内核 / 枚举失败）
    ''' 返回空字符串，信息层据此退回只显示"GPU"。</para></summary>
    Friend Function 解码GPU显示文本() As String
        Dim 索引 = 安全读取会话(Function(目标) 目标.实际解码适配器索引(), -1)
        If 索引 < 0 Then Return String.Empty
        If 索引 = 解码设备缓存索引 Then Return 解码设备缓存名称
        Dim 名称 = GPU解码设备.按索引名称(索引)
        解码设备缓存索引 = 索引
        解码设备缓存名称 = If(名称, String.Empty)
        Return 解码设备缓存名称
    End Function

    Friend Function 蓝牙补偿图层文本() As String
        Return 蓝牙补偿信息行
    End Function
    Private 当前音量 As Single = 1.0F
    Private 当前播放速度 As Double = 1.0R
    Private 已静音 As Boolean
    Private 正在切换会话 As Boolean
    Private 已释放 As Boolean
    ' 一次只有最新一次用户 seek 持有看门狗；旧请求用代次淘汰，避免旧完成事件
    ' 把新目标误判成成功。原生 OperationCompleted 不携带请求 id，所以还要用
    ' 事件里的实际位置做一次目标匹配。
    Private Shared ReadOnly 跳转超时 As TimeSpan = TimeSpan.FromSeconds(10)
    Private 跳转等待 As TaskCompletionSource(Of Boolean)
    Private 跳转等待会话 As 播放器会话
    Private 跳转等待目标 As TimeSpan
    Private 跳转等待总时长 As TimeSpan
    Private 跳转等待代次 As Long

    Public Sub New(输出窗口提供器 As Func(Of IntPtr), 事件同步上下文 As SynchronizationContext,
                   Optional 初始解码器 As 解码模式 = 解码模式.CPU)
        ArgumentNullException.ThrowIfNull(输出窗口提供器)
        If 初始解码器 <> 解码模式.CPU AndAlso 初始解码器 <> 解码模式.GPU Then
            Throw New ArgumentOutOfRangeException(NameOf(初始解码器))
        End If
        Me.输出窗口提供器 = 输出窗口提供器
        Me.事件同步上下文 = 事件同步上下文
        当前解码器 = 初始解码器
        用户解码器偏好 = 初始解码器
        当前色彩输出 = 自动HDR目标模式()
        HDR色彩输出偏好 = 当前色彩输出
    End Sub

    Public Event 状态已变化 As EventHandler
    Public Event 媒体已打开 As EventHandler(Of 播放器媒体事件参数)
    ''' <summary>首帧真正上屏后转发一次；系统媒体缩略图在没有封面时用它补第一帧。</summary>
    Public Event 首帧呈现 As EventHandler(Of 首帧呈现事件参数)
    Public Event 播放结束 As EventHandler
    Public Event 播放错误 As EventHandler(Of 播放器错误事件参数)
    Public Event 操作提示 As EventHandler(Of 播放器操作提示事件参数)
    ' 原生跳转真正落点确认（精确/参考帧或关键帧降级都走这里），供界面解除
    ' 进度条的临时保持值并按实际快照收敛。
    Friend Event 跳转落点已确认 As EventHandler(Of 播放器跳转请求事件参数)
    Public Event HDR输出状态已确认 As EventHandler(Of 播放器HDR状态事件参数)
    Public Event 外部字幕已加载 As EventHandler(Of 播放器字幕事件参数)
    Public Event 字幕选择已变化 As EventHandler
    Public Event 外部弹幕已加载 As EventHandler(Of 播放器弹幕事件参数)
    Public Event 外部歌词已加载 As EventHandler(Of 播放器歌词事件参数)
    ' 播放速度变化只用于宿主侧同步（SMTC PlaybackRate）；内核不产生该事件，
    ' 由本类的 设置播放速度 成功下发后主动 raise。事件在调用线程上同步触发。
    Public Event 播放速度已变化 As EventHandler

    Public ReadOnly Property 解码器 As 解码模式
        Get
            Return 当前解码器
        End Get
    End Property

    Public ReadOnly Property 解码器偏好 As 解码模式
        Get
            Return 用户解码器偏好
        End Get
    End Property

    Public ReadOnly Property 色彩模式 As 色彩输出模式
        Get
            Return 当前色彩输出
        End Get
    End Property

    Public ReadOnly Property 音量 As Single
        Get
            Return 当前音量
        End Get
    End Property

    Public ReadOnly Property 静音 As Boolean
        Get
            Return 已静音
        End Get
    End Property

    ''' <summary>当前播放速度（1.0 = 原速）。SMTC 的 PlaybackRate 从这里读，不读内核会话。</summary>
    Public ReadOnly Property 播放速度 As Double
        Get
            Return 当前播放速度
        End Get
    End Property

    Public ReadOnly Property WASAPI模式 As WASAPI共享模式
        Get
            Return 当前WASAPI模式
        End Get
    End Property

    Public ReadOnly Property 是否正在切换 As Boolean
        Get
            Return 正在切换会话
        End Get
    End Property

    Public ReadOnly Property 是否有媒体 As Boolean
        Get
            Return 会话 IsNot Nothing AndAlso Not String.IsNullOrEmpty(当前文件路径)
        End Get
    End Property

    Public ReadOnly Property 当前媒体是视频 As Boolean
        Get
            If Not 是否有媒体 Then Return False
            Dim 信息 = 安全读取媒体信息()
            Return 有视频轨(信息)
        End Get
    End Property

    Private Shared Function 有视频轨(信息 As 媒体信息) As Boolean
        Return 信息 IsNot Nothing AndAlso 信息.流 IsNot Nothing AndAlso Not 信息.是静态图片 AndAlso
            信息.流.Any(Function(x) x IsNot Nothing AndAlso
                String.Equals(x.类型, "video", StringComparison.OrdinalIgnoreCase) AndAlso Not x.是封面图)
    End Function

    Public ReadOnly Property 当前字幕 As 外部字幕轨道
        Get
            Return If(AI字幕已启用, Nothing, Volatile.Read(当前字幕轨道))
        End Get
    End Property

    Public ReadOnly Property 已导入字幕 As 外部字幕轨道
        Get
            Return Volatile.Read(已导入外部字幕)
        End Get
    End Property

    Public ReadOnly Property 可用外部字幕 As IReadOnlyList(Of 外部字幕候选)
        Get
            Return Volatile.Read(外部字幕候选快照)
        End Get
    End Property

    ''' <summary>-3 表示 AI 字幕，-2 表示关闭，-1 表示外部字幕，非负数表示内嵌字幕流索引。</summary>
    Public ReadOnly Property 当前字幕流索引 As Integer
        Get
            Return If(AI字幕已启用, 字幕来源AI, Volatile.Read(当前字幕来源索引))
        End Get
    End Property

    Public ReadOnly Property 当前媒体路径 As String
        Get
            Return 当前文件路径
        End Get
    End Property

    Public ReadOnly Property 当前弹幕 As 弹幕资料库
        Get
            Return Volatile.Read(当前弹幕资料库)
        End Get
    End Property

    Public ReadOnly Property 当前歌词 As LRC歌词资料
        Get
            Return Volatile.Read(当前歌词资料)
        End Get
    End Property

    Public ReadOnly Property 当前音乐有封面 As Boolean
        Get
            Return Volatile.Read(当前音乐包含封面)
        End Get
    End Property

    Friend Sub 提交定时文字图层(画布大小 As Size, 命令 As IReadOnlyList(Of 定时文字命令),
                          序号 As ULong, 目标帧率 As Single)
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing Then Return
        Try
            目标.设置定时文字图层(画布大小, 命令, 序号, 目标帧率)
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
        End Try
    End Sub

    Friend Sub 提交弹幕图层(画布大小 As Size, 命令 As IReadOnlyList(Of 定时文字命令),
                        序号 As ULong, 目标帧率 As Single)
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing Then Return
        Try
            目标.设置弹幕图层(画布大小, 命令, 序号, 目标帧率)
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
        End Try
    End Sub

    Friend Sub 提交播放器信息图层(画布大小 As Size, 命令 As IReadOnlyList(Of 定时文字命令),
                              序号 As ULong, 目标帧率 As Single)
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing Then Return
        Try
            目标.设置播放器信息图层(画布大小, 命令, 序号, 目标帧率)
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
        End Try
    End Sub

    Friend Function 提交歌词图层(画布大小 As Size, 命令 As IReadOnlyList(Of 定时文字命令),
                            序号 As ULong, 目标帧率 As Single, 呈现设置 As 歌词呈现设置) As Boolean
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing Then Return False
        Try
            目标.设置歌词图层(画布大小, 命令, 序号, 目标帧率, 呈现设置)
            Return True
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
        End Try
        Return False
    End Function

    Friend Function 读取定时文字状态() As 定时文字状态
        Return 安全读取会话(Function(目标) 目标.当前定时文字状态)
    End Function

    Friend Function 读取弹幕状态() As 定时文字状态
        Return 安全读取会话(Function(目标) 目标.当前弹幕状态)
    End Function

    Public Function 安全读取快照() As 播放器快照
        Return 安全读取会话(Function(目标) 目标.当前快照)
    End Function

    ''' <summary>视口封顶是会话内状态；旧内核缺导出时返回 False，不打断窗口尺寸逻辑。</summary>
    Friend Function 尝试设置原生尺寸封顶(开启 As Boolean) As Boolean
        Return 安全读取会话(Function(目标) 目标.尝试设置原生尺寸封顶(开启), False)
    End Function

    ''' <summary>截图用：离屏回读一帧（源分辨率）。内核不支持或没有画面时返回 Nothing，
    ''' 由调用方回落到屏幕抓取。</summary>
    Friend Function 读取原始帧() As Bitmap
        Return 安全读取会话(Function(目标) 目标.读取原始帧(), Nothing)
    End Function

    ''' <summary>保存当前 HDR 输出链的 JPEG XL 10 位截图；不支持或失败时返回 False。</summary>
    Friend Function 保存原始帧为Jxl(路径 As String) As Boolean
        Return 安全读取会话(Function(目标) 目标.保存原始帧为Jxl(路径), False)
    End Function

    ''' <summary>从同一锁定缓存帧导出 JPEG XL 与 SDR 配对 PNG；失败时返回 Nothing。</summary>
    Friend Function 保存原始帧为Jxl并读取同帧Png(路径 As String) As Bitmap
        Return 安全读取会话(Function(目标) 目标.保存原始帧为Jxl并读取同帧Png(路径), Nothing)
    End Function

    ''' <summary>系统媒体缩略图用：优先取 SDR 合成帧（HDR 源也能得到可直接上屏的
    ''' 8 位图像），失败再回落到源分辨率原帧；没有画面时返回 Nothing。</summary>
    Friend Function 读取缩略图帧() As Bitmap
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing Then Return Nothing
        Try
            Return 目标.读取SDR合成帧()
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
        Catch ex As Exception
        End Try
        Try
            Return 目标.读取原始帧()
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
        Catch ex As Exception
        End Try
        Return Nothing
    End Function

    Friend Function 读取音频峰值() As Single()
        Return 安全读取会话(Function(目标) 目标.读取音频峰值(), Array.Empty(Of Single)())
    End Function

    Public Function 安全读取媒体信息() As 媒体信息
        Return 安全读取会话(Function(目标) 目标.当前媒体信息)
    End Function

    ''' <summary>本次播放期间内核记录的就地诊断（换行分隔；只驻内存、不落盘；无会话/无记录答空串）。</summary>
    Public Function 安全读取诊断记录() As String
        Return 安全读取会话(Function(目标) 目标.诊断记录, String.Empty)
    End Function

    ''' <summary>当前会话的原生句柄；无会话 / 会话已释放答 Nothing。
    ''' AI 字幕管道的取数线程每轮调它：句柄随会话销毁自然失效，不存在悬空解引用
    ''' （"取到句柄后会话恰好释放"的竞态由管道逐轮 ObjectDisposedException 容错兜住）。</summary>
    Friend Function 取当前句柄() As 播放器原生句柄
        Return 安全读取会话(Function(目标) 目标.取得句柄())
    End Function

    ''' <summary>色彩变换通路已读到的内容分类文本（模块产出；无会话 / 未解锁 / 无分类时答空串）。
    ''' 供信息图层 HDR 行的外部增强等级段与测试读取，任何时候都能安全问。</summary>
    Public Function 读取色彩变换内容描述() As String
        Return 安全读取会话(Function(目标) 目标.色彩变换内容描述, String.Empty)
    End Function

    ''' <summary>色彩变换通路最近一帧的逐帧峰值（尼特；无会话 / 未解锁 / 无模块峰值块时 0）。
    ''' 供信息图层 HDR 行的逐帧源峰值段读取，任何时候都能安全问。</summary>
    Public Function 读取色彩变换外部峰值尼特() As Single
        Return 安全读取会话(Function(目标) 目标.色彩变换外部峰值尼特, 0F)
    End Function

    ''' <summary>模块自发布的残差合成状态行（模块自己的措辞，宿主原样显示不解释；
    ''' 通路未跑 / 模块没说时为空串）。
    ''' 供信息图层 HDR 行的合成状态段与测试读取，任何时候都能安全问。</summary>
    Public Function 读取色彩变换合成文本() As String
        Return 安全读取会话(Function(目标) 目标.色彩变换合成文本, String.Empty)
    End Function

    ''' <summary>解锁成功后调用：把注入通路从“补装载已放弃”里拉回来。
    ''' 无会话 / 模块仍不可用 / 任何异常都答 False，绝不影响解锁流程本身。</summary>
    Public Function 唤醒色彩变换通路() As Boolean
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing Then Return False
        Try
            Return 目标.唤醒色彩变换通路()
        Catch ex As ObjectDisposedException
        Catch ex As Exception
        End Try
        Return False
    End Function

    Private Function 安全读取会话(Of T)(读取 As Func(Of 播放器会话, T), Optional 默认值 As T = Nothing) As T
        Dim 目标 = 会话
        If 目标 Is Nothing Then Return 默认值
        Try
            Return 读取(目标)
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
            If CInt(ex.结果码) = CInt(原生播放器结果.参数无效) AndAlso Not 已报告接口拒绝 Then
                ' 只有『参数无效』这一类才是 ABI 违约：结构体尺寸或版本对不上时内核会拒绝
                ' 每一次 FFF3FP_GetSnapshot。其余结果码沿用原有的静默回落，因为一次采样
                ' 失败不该打断播放。
                已报告接口拒绝 = True
                Dim 拒绝消息 = ex.Message &
                    " | FFF.Native.dll 与本程序不是同一次发布：请一起替换 GUI 与内核。"
                RaiseEvent 播放错误(Me, New 播放器错误事件参数(拒绝消息, "内核接口版本不匹配"))
            End If
        End Try
        Return 默认值
    End Function

    Friend Sub 设置360视角(启用 As Boolean, 水平角度 As Single, 垂直角度 As Single,
                       Optional 视场角 As Single = 90.0F)
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing Then Return
        Try
            目标.设置360视角(启用, 水平角度, 垂直角度, 视场角)
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
        End Try
    End Sub

    ''' <summary>视图旋转（四分一转，顺时针 0..3）。转发到会话层，失败静默。
    ''' 图片与视频通用：源的自动旋转由内核在打开时套用，这里只处理用户的手动调整。</summary>
    Friend Sub 设置视图旋转(四分一转 As UInteger)
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing Then Return
        Try
            目标.设置视图旋转(四分一转)
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
        End Try
    End Sub

    ''' <summary>本机内核是否提供 RTX 视频超分辨率。False 时 UI 应置灰并说明，
    ''' 而不是让开关看起来"开了却没效果"。</summary>
    Friend ReadOnly Property 支持视频超分辨率 As Boolean
        Get
            Dim 目标 = 会话
            If 已释放 OrElse 目标 Is Nothing Then Return 播放器原生接口.支持视频超分辨率
            Return 目标.支持视频超分辨率
        End Get
    End Property

    ''' <summary>RTX 视频超分辨率开关。转发到会话层，失败静默（同 设置视图旋转）。</summary>
    Friend Sub 设置视频超分辨率(开启 As Boolean)
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing Then Return
        Try
            目标.设置视频超分辨率(开启)
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
        End Try
    End Sub

    ''' <summary>读取 VSR 状态并翻成可显示文本。读不到（内核不支持或会话未建立）返回 Nothing，
    ''' 由 UI 显示"未读取"——不伪造一个"未生效"。</summary>
    Friend Function 视频超分辨率状态文本() As String
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing Then Return Nothing
        Try
            Dim 状态 As 原生视频超分辨率状态
            If Not 目标.读取视频超分辨率状态(状态) Then Return Nothing
            Return 播放器会话.视频超分辨率状态文本(状态)
        Catch ex As ObjectDisposedException
            Return Nothing
        Catch ex As 播放器异常
            Return Nothing
        End Try
    End Function

    ''' <summary>Tab 图层的超分行（逐帧现读，不走 播放器视频超分辨率控制器 的缓存：
    ''' 那份只在开页与勾选时更新，恰好错过了内核真正做判定的那一刻）。
    ''' 读不到时答 Nothing，图层就不显示这一行——不伪造一个"未生效"。</summary>
    Friend Function 读取视频超分辨率图层文本() As String
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing Then Return Nothing
        ' 图片和纯音频没有视频处理通道；图层不显示这一行，避免把
        ' “仅 DX11 可用”之类的后端说明误读成当前媒体的能力结论。
        If Not 当前媒体是视频 Then Return Nothing
        Try
            Dim 状态 As 原生视频超分辨率状态
            If Not 目标.读取视频超分辨率状态(状态) Then Return Nothing
            Return 播放器会话.视频超分辨率图层文本(状态)
        Catch ex As ObjectDisposedException
            Return Nothing
        Catch ex As 播放器异常
            Return Nothing
        End Try
    End Function

    ''' <summary>本机内核是否提供自动 HDR（TrueHDR）入口。False 时 UI 应置灰并说明。</summary>
    Friend ReadOnly Property 支持视频自动HDR As Boolean
        Get
            Dim 目标 = 会话
            If 已释放 OrElse 目标 Is Nothing Then Return 播放器原生接口.支持视频自动HDR
            Return 目标.支持视频自动HDR
        End Get
    End Property

    ''' <summary>自动 HDR 开关。转发到会话层，失败静默（同 设置视频超分辨率）。
    ''' compare 模式激活时内核返回 InvalidState，同样被静默吞掉——UI 已先行置灰。</summary>
    Friend Sub 设置视频自动HDR(开启 As Boolean)
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing Then Return
        Try
            目标.设置视频自动HDR(开启)
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
        End Try
    End Sub

    ''' <summary>本机内核是否提供显式 VRR 策略入口。False 时 UI 应置灰并说明。</summary>
    Friend ReadOnly Property 支持VRR配置 As Boolean
        Get
            Dim 目标 = 会话
            If 已释放 OrElse 目标 Is Nothing Then Return 播放器原生接口.支持VRR配置
            Return 目标.支持VRR配置
        End Get
    End Property

    ''' <summary>显式 VRR 开关。转发到会话层，失败静默（同 设置视频超分辨率）。
    ''' 限制：宿主不探测面板 VRR 能力、内核也不自动回退固定刷新率路径；固定刷新率面板
    ''' 误开会撕裂，需由用户确认显示器处于 VRR 模式后再开。</summary>
    Friend Sub 设置VRR(启用 As Boolean)
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing Then Return
        Try
            目标.设置VRR(启用)
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
        End Try
    End Sub

    ''' <summary>静态图片 GainMap 开关的宿主镜像（原生无 Getter）。
    ''' 原生每张开图都复位为"启用"，故 Form1 在 媒体已打开 时把它复位为 True；
    ''' 只在一次切换成功后才随原生提交，失败保持旧值——UI 文本以此为准。</summary>
    Friend Property GainMap已启用 As Boolean = True

    ''' <summary>在 GainMap 与原始底图之间切换。
    ''' 读当前镜像 → 调原生 setter → 成功后**重取一次媒体信息 JSON**，以原生上报的
    ''' gainmap.enabled 校准镜像（原生为准）；老内核不发该键时回退到 setter 镜像。
    ''' 失败（非静图 / 无可用底图 / 内核无此导出）返回 False，镜像保持旧值，由 UI 恢复并提示。</summary>
    Friend Function 切换GainMap() As Boolean
        Dim 目标 = 会话
        Dim 信息 = 安全读取媒体信息()
        If 已释放 OrElse 目标 Is Nothing OrElse 信息 Is Nothing OrElse
            Not 信息.是静态图片 OrElse 信息.GainMap Is Nothing OrElse Not 信息.GainMap.可用 Then
            Return False
        End If
        Dim 新值 = Not GainMap已启用
        Try
            If Not 目标.设置GainMap启用(新值) Then Return False
            ' 原生无 Getter 导出，但 SetGainMapEnabled 成功后重取 GetMediaInfo JSON，
            ' 借 gainmap.enabled 读到原生实际开关；键缺失（老内核）时回退到 setter 镜像。
            GainMap已启用 = 读取GainMap实际开关(目标, 新值)
            Return True
        Catch ex As ObjectDisposedException
            Return False
        Catch ex As 播放器异常
            Return False
        End Try
    End Function

    ''' <summary>从刚重取的媒体信息 JSON 读 gainmap.enabled；读不到 / 键缺失时回退到 回退值。</summary>
    Private Shared Function 读取GainMap实际开关(目标 As 播放器会话, 回退值 As Boolean) As Boolean
        Try
            Dim gm = 目标.当前媒体信息?.GainMap
            If gm Is Nothing OrElse Not gm.启用.HasValue Then Return 回退值
            Return gm.启用.Value
        Catch ex As ObjectDisposedException
            Return 回退值
        Catch ex As 播放器异常
            Return 回退值
        End Try
    End Function

    ''' <summary>读取自动 HDR 状态并翻成可显示文本。读不到返回 Nothing，由 UI 显示"未读取"。</summary>
    Friend Function 视频自动HDR状态文本() As String
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing Then Return Nothing
        Try
            Dim 状态 As 原生视频自动HDR状态
            If Not 目标.读取视频自动HDR状态(状态) Then Return Nothing
            Return 播放器会话.视频自动HDR状态文本(状态)
        Catch ex As ObjectDisposedException
            Return Nothing
        Catch ex As 播放器异常
            Return Nothing
        End Try
    End Function

    ''' <summary>Tab 图层的自动 HDR 行（逐帧现读，不走 播放器视频自动HDR控制器 的缓存：
    ''' 那份只在开页与勾选时更新，恰好错过了内核真正做判定的那一刻）。
    ''' 读不到时答 Nothing，图层就不显示这一行——不伪造一个"未生效"。</summary>
    Friend Function 读取视频自动HDR图层文本() As String
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing Then Return Nothing
        ' 与超分行同一口径：只有带视频轨的媒体才显示自动 HDR 判定。
        If Not 当前媒体是视频 Then Return Nothing
        Try
            Dim 状态 As 原生视频自动HDR状态
            If Not 目标.读取视频自动HDR状态(状态) Then Return Nothing
            Return 播放器会话.视频自动HDR图层文本(状态)
        Catch ex As ObjectDisposedException
            Return Nothing
        Catch ex As 播放器异常
            Return Nothing
        End Try
    End Function

    ''' <summary>手动旋转：顺时针 / 逆时针 90°。R = 顺，Shift+R = 逆。</summary>
    Friend Sub 手动旋转(顺时针 As Boolean)
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing Then Return
        Try
            目标.手动旋转(顺时针)
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
        End Try
    End Sub

    ''' <summary>当前视图旋转（四分一转，顺时针）。内核不支持时恒为 0。</summary>
    Friend ReadOnly Property 当前视图旋转 As UInteger
        Get
            Dim 目标 = 会话
            If 已释放 OrElse 目标 Is Nothing Then Return 0UI
            Try
                Return 目标.本机旋转
            Catch ex As ObjectDisposedException
            Catch ex As 播放器异常
            End Try
            Return 0UI
        End Get
    End Property

    ''' <summary>图片模式：缩放 + 平移（转发到会话层，失败静默）。</summary>
    Friend Sub 设置视图变换(缩放 As Single, 水平平移 As Single, 垂直平移 As Single)
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing Then Return
        Try
            目标.设置视图变换(缩放, 水平平移, 垂直平移)
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
        End Try
    End Sub

    ''' <summary>图片模式：以光标为锚做一次缩放步进（转发到会话层）。
    ''' 返回 False 表示内核没有该导出，调用方回退到"改缩放 + 归零平移"。</summary>
    Friend Function 光标锚定缩放(倍数 As Single, 锚点水平 As Single, 锚点垂直 As Single,
                                 ByRef 结果缩放 As Single) As Boolean
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing Then Return False
        Try
            Return 目标.光标锚定缩放(倍数, 锚点水平, 锚点垂直, 结果缩放)
        Catch ex As ObjectDisposedException
            Return False
        Catch ex As 播放器异常
            Return False
        End Try
    End Function

    Friend Function 平移视图(水平位移 As Single, 垂直位移 As Single) As Boolean
        Return 安全读取会话(Function(目标) 目标.平移视图(水平位移, 垂直位移), False)
    End Function

    Friend Function 读取图片缩放(ByRef 当前倍率 As Single, ByRef 最小倍率 As Single,
                             ByRef 最大倍率 As Single) As Boolean
        Dim 目标 = 会话
        If 已释放 OrElse 正在切换会话 OrElse 目标 Is Nothing Then Return False
        Try
            Return 目标.读取图片缩放(当前倍率, 最小倍率, 最大倍率)
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
        End Try
        Return False
    End Function

    ''' <summary>交换链呈现计数（P0-2）。旧内核或会话不可用时返回 ULong.MaxValue 哨兵，
    ''' 调用方据此退化为「每 tick 都下发」，不会把能力不可用升级成动画停摆。</summary>
    Friend Function 读取呈现计数() As ULong
        Dim 目标 = 会话
        If 已释放 OrElse 正在切换会话 OrElse 目标 Is Nothing Then Return ULong.MaxValue
        Try
            Return 目标.读取呈现计数()
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
        End Try
        Return ULong.MaxValue
    End Function

    ''' <summary>返回图片信息；失败或非图片返回 Nothing。</summary>
    Friend Function 取图片信息() As 原生图片信息?
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing Then Return Nothing
        Try
            Return 目标.取图片信息()
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
        End Try
        Return Nothing
    End Function

    ''' <summary>动画图默认停首帧（设计 G4）：停住播放并回到第一帧。幂等，可重复调用。
    ''' 预留：当前媒体打开流程未调用（动图打开即播放）；接线时必须以
    ''' <see cref="取图片信息"/> 的动画标志为判据，并保留视频会话不触发的断言。</summary>
    Friend Sub 停在首帧()
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing Then Return
        Try
            目标.暂停()
            目标.跳转(TimeSpan.Zero)
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
        End Try
    End Sub

    Public Sub 打开媒体(路径 As String, Optional 从播放列表 As Boolean = False)
        If 已释放 Then Return
        后台任务.观察(打开媒体Async(路径, 从播放列表))
    End Sub

    ''' <summary>在当前视频时间线上加载 MKA 外挂音频。</summary>
    Public Sub 加载外部音轨(路径 As String)
        If 已释放 OrElse String.IsNullOrWhiteSpace(路径) Then Return
        If Not 当前媒体是视频 Then Return
        If Not File.Exists(路径) OrElse Not 外部音频自动加载器.是支持的音频文件(路径) Then
            RaiseEvent 播放错误(Me, New 播放器错误事件参数(
                "仅可加载存在的 MKA 外挂音频文件。", "无法加载外挂音频"))
            Return
        End If

        取消外部音频加载()
        Try
            会话?.加载外部音轨(Path.GetFullPath(路径))
        Catch ex As Exception
            If Not 已释放 Then
                RaiseEvent 播放错误(Me, New 播放器错误事件参数(ex.Message, "无法加载外挂音频"))
            End If
        End Try
    End Sub

    Public Function 打开媒体Async(路径 As String, Optional 从播放列表 As Boolean = False) As Task
        If 已释放 Then Return Task.CompletedTask
        Dim 完整路径 = If(媒体路径.规范网络路径(路径), 光盘路径.取得媒体路径(路径))
        If 完整路径 Is Nothing Then Return Task.CompletedTask
        ' 只有「用户打开媒体」这一路读进度记忆；换解码器 / 换流等内部切换仍以调用方
        ' 传入的恢复位置为准——那条路上"当前位置"必须原样保留，不能被历史进度覆盖。
        Dim 尺寸策略 = If(从播放列表, 设置.实例对象.播放列表打开视频尺寸, 设置.实例对象.单独打开视频尺寸)
        Return 切换媒体会话Async(完整路径, 用户解码器偏好, TimeSpan.Zero,
                                  True, -1, -1, False, 使用进度记忆:=True, 打开尺寸策略:=尺寸策略)
    End Function

    ''' <summary>
    ''' 在不重建媒体会话、不改变播放位置的前提下替换外部字幕。新文件先在
    ''' 后台完整解析，成功后才交换轨道；加载失败期间旧字幕始终保持可用。
    ''' 字幕容器（MKS）可用 <paramref name="指定流索引"/> 精确选轨，-1 表示自动选轨。
    ''' </summary>
    Public Sub 替换字幕(路径 As String, Optional 指定流索引 As Integer = -1)
        If 已释放 OrElse String.IsNullOrWhiteSpace(路径) Then Return
        If Not 是否有媒体 Then
            RaiseEvent 播放错误(Me, New 播放器错误事件参数("请先播放媒体，再加载外部字幕。", "无法加载字幕"))
            Return
        End If
        If Not File.Exists(路径) OrElse Not 外部字幕自动加载器.是支持的字幕文件(路径) Then
            RaiseEvent 播放错误(Me, New 播放器错误事件参数("仅可加载存在的 SRT、ASS、SSA、SUP 或 MKS 字幕文件。", "无法加载字幕"))
            Return
        End If
        Dim 本次取消 As New CancellationTokenSource()
        Dim 上次取消 = Interlocked.Exchange(字幕加载取消, 本次取消)
        上次取消?.Cancel()
        Dim 媒体路径 = 当前文件路径
        Dim 忽略 = 替换字幕Async(Path.GetFullPath(路径), 媒体路径, 本次取消, 指定流索引)
    End Sub

    Private Async Function 替换字幕Async(字幕路径 As String, 媒体路径 As String,
                                       本次取消 As CancellationTokenSource,
                                       指定流索引 As Integer) As Task
        Dim 候选轨道 As 外部字幕轨道 = Nothing
        Try
            候选轨道 = Await 外部字幕自动加载器.加载字幕Async(字幕路径, 媒体路径, 本次取消.Token, 指定流索引)
            If Not 字幕加载仍有效(媒体路径, 本次取消) Then Return
            AI字幕?.作为字幕源停用()
            关闭光盘字幕()
            ' Interlocked documents the publication contract for test hosts that
            ' do not provide a UI SynchronizationContext. In the application the
            ' continuation and renderer timer are additionally serialized by UI.
            Dim 参数 As New 播放器字幕事件参数(候选轨道.路径, 候选轨道.格式)
            注册容器字幕轨候选(候选轨道)
            发布外部字幕(候选轨道)
            候选轨道 = Nothing
            RaiseEvent 外部字幕已加载(Me, 参数)
        Catch ex As OperationCanceledException
            ' A newer manual choice, media replacement or shutdown superseded it.
        Catch ex As Exception
            If Not 已释放 AndAlso Not 本次取消.IsCancellationRequested Then
                RaiseEvent 播放错误(Me, New 播放器错误事件参数(ex.Message, "无法加载字幕"))
            End If
        Finally
            候选轨道?.释放()
            Interlocked.CompareExchange(字幕加载取消, Nothing, 本次取消)
            本次取消.Dispose()
        End Try
    End Function

    ''' <summary>
    ''' 字幕容器（MKS）加载成功后，把容器内全部轨注册为候选（带轨信息）供菜单切轨；
    ''' 同路径的文件级候选（轨索引 -1）已被轨级候选取代，一并移除避免菜单重复。
    ''' </summary>
    Private Sub 注册容器字幕轨候选(轨道 As 外部字幕轨道)
        If 轨道.容器字幕轨 Is Nothing OrElse 轨道.容器字幕轨.Length = 0 Then
            添加外部字幕候选(轨道.路径, 轨道.格式)
            Return
        End If
        Dim 完整路径 = Path.GetFullPath(轨道.路径)
        Dim 剩余 = Volatile.Read(外部字幕候选快照).Where(
            Function(x) Not (String.Equals(x.路径, 完整路径, StringComparison.OrdinalIgnoreCase) AndAlso
                             x.轨索引 < 0)).ToArray()
        Volatile.Write(外部字幕候选快照, 剩余)
        For Each 轨 In 轨道.容器字幕轨
            添加外部字幕候选(轨道.路径, 轨道.格式, 轨)
        Next
    End Sub

    ''' <summary>AI 实时字幕控制器（Form1 注入）。字幕来源是一个四选一：
    ''' 关 / 内嵌 / 外挂 / AI 实时；这里不建它，只负责互斥。</summary>
    Friend Property AI字幕 As 播放器AI字幕控制器

    ''' <summary>字幕列表是否该摆出「AI 实时字幕」这一项（装了有效包才摆）。</summary>
    Friend ReadOnly Property 可显示AI字幕 As Boolean
        Get
            Return AI字幕 IsNot Nothing AndAlso AI字幕.有可用包
        End Get
    End Property

    ''' <summary>AI 字幕此刻是不是当前字幕来源（列表勾选态用它）。</summary>
    Friend ReadOnly Property AI字幕已启用 As Boolean
        Get
            Return AI字幕 IsNot Nothing AndAlso AI字幕.启用
        End Get
    End Property

    ''' <summary>把 AI 字幕选为当前字幕来源：普通字幕让位，worker/tap 由控制器起。</summary>
    Public Sub 选择AI字幕()
        If 已释放 Then Return
        Dim AI = AI字幕
        If AI Is Nothing Then Return
        AI.作为字幕源启用()
    End Sub

    Public Sub 关闭字幕()
        If 已释放 Then Return
        AI字幕?.作为字幕源停用()
        清除普通字幕选择()
    End Sub

    Friend Sub 切换到AI字幕()
        If 已释放 OrElse Not AI字幕已启用 Then Return
        清除普通字幕选择()
        ' 若刚才取消了第一次目录扫描，仍要提供同名外挂候选供用户手动切换。
        If 是否有媒体 AndAlso 可用外部字幕.Count = 0 Then 开始自动加载字幕(当前文件路径)
    End Sub

    Private Sub 关闭光盘字幕()
        If 读取光盘状态().已打开 Then 光盘导航(光盘命令.字幕, 0)
    End Sub

    Private Sub 清除普通字幕选择()
        取消字幕加载()
        Dim 待释放内嵌 = Interlocked.Exchange(当前内嵌字幕, Nothing)
        Interlocked.Exchange(当前字幕轨道, Nothing)
        Volatile.Write(当前字幕来源索引, 字幕来源关闭)
        待释放内嵌?.释放()
        关闭光盘字幕()
        RaiseEvent 字幕选择已变化(Me, EventArgs.Empty)
        RaiseEvent 状态已变化(Me, EventArgs.Empty)
    End Sub

    Public Sub 选择外部字幕()
        If 已释放 Then Return
        Dim 外部 = Volatile.Read(已导入外部字幕)
        If 外部 Is Nothing Then Return
        取消字幕加载()
        AI字幕?.作为字幕源停用()
        关闭光盘字幕()
        Dim 待释放内嵌 = Interlocked.Exchange(当前内嵌字幕, Nothing)
        Interlocked.Exchange(当前字幕轨道, 外部)
        Volatile.Write(当前字幕来源索引, 字幕来源外部)
        待释放内嵌?.释放()
        RaiseEvent 字幕选择已变化(Me, EventArgs.Empty)
        RaiseEvent 状态已变化(Me, EventArgs.Empty)
    End Sub

    ''' <summary>选择外部字幕；字幕容器（MKS）可带轨索引切轨，-1 表示文件本身。</summary>
    Public Sub 选择外部字幕(路径 As String, Optional 指定流索引 As Integer = -1)
        If 已释放 OrElse String.IsNullOrWhiteSpace(路径) Then Return
        Dim 完整路径 = Path.GetFullPath(路径)
        Dim 已加载 = Volatile.Read(已导入外部字幕)
        If 已加载 IsNot Nothing AndAlso
            String.Equals(已加载.路径, 完整路径, StringComparison.OrdinalIgnoreCase) Then
            ' 同一容器的另一条轨：重新加载并原子换轨。
            If 指定流索引 >= 0 AndAlso 指定流索引 <> 已加载.流索引 Then
                替换字幕(完整路径, 指定流索引)
            Else
                选择外部字幕()
            End If
        Else
            替换字幕(完整路径, 指定流索引)
        End If
    End Sub

    Public Sub 选择内嵌字幕(流索引 As Integer)
        If 已释放 OrElse 正在切换会话 OrElse 流索引 < 0 Then Return
        Dim 光盘 = 读取光盘状态()
        If 光盘.已打开 Then
            Dim 字幕信息 = 安全读取媒体信息()?.流.Where(Function(x) x.类型 = "subtitle").ToArray()
            If 字幕信息 IsNot Nothing Then
                Dim 编号 = Array.FindIndex(字幕信息, Function(x) x.索引 = 流索引)
                If 编号 >= 0 Then
                    清除普通字幕选择()
                    AI字幕?.作为字幕源停用()
                    光盘导航(光盘命令.字幕, 编号 + 1)
                    Volatile.Write(当前字幕来源索引, 流索引)
                    RaiseEvent 字幕选择已变化(Me, EventArgs.Empty)
                End If
            End If
            Return
        End If
        Dim 信息 = 安全读取媒体信息()
        Dim 字幕流 = 信息?.流.FirstOrDefault(
            Function(x) x.索引 = 流索引 AndAlso String.Equals(x.类型, "subtitle", StringComparison.OrdinalIgnoreCase))
        If 字幕流 Is Nothing OrElse String.IsNullOrWhiteSpace(当前文件路径) Then Return
        If 当前字幕流索引 = 流索引 AndAlso Volatile.Read(当前内嵌字幕) IsNot Nothing Then Return

        Dim 本次取消 As New CancellationTokenSource()
        Dim 上次取消 = Interlocked.Exchange(字幕加载取消, 本次取消)
        上次取消?.Cancel()
        Dim 媒体路径 = 当前文件路径
        Dim 忽略 = 选择内嵌字幕Async(媒体路径, 字幕流, 本次取消)
    End Sub

    Private Async Function 选择内嵌字幕Async(媒体路径 As String, 字幕流 As 媒体流信息,
                                          本次取消 As CancellationTokenSource) As Task
        Dim 候选轨道 As 外部字幕轨道 = Nothing
        Try
            候选轨道 = Await Task.Run(
                Function() 外部字幕自动加载器.加载内嵌字幕(媒体路径, 字幕流, 本次取消.Token),
                本次取消.Token)
            If Not 字幕加载仍有效(媒体路径, 本次取消) Then Return

            AI字幕?.作为字幕源停用()
            发布内嵌字幕(候选轨道, 字幕流.索引)
            候选轨道 = Nothing
        Catch ex As OperationCanceledException
        Catch ex As Exception
            If Not 已释放 AndAlso Not 本次取消.IsCancellationRequested Then
                RaiseEvent 播放错误(Me, New 播放器错误事件参数(ex.Message, "无法加载内嵌字幕"))
            End If
        Finally
            候选轨道?.释放()
            Interlocked.CompareExchange(字幕加载取消, Nothing, 本次取消)
            本次取消.Dispose()
        End Try
    End Function

    ''' <summary>
    ''' 在不重建媒体会话、不改变播放位置的前提下替换 XML 弹幕。候选文件必须先在
    ''' 后台完整解析；解析失败或请求被后续操作取代时，当前弹幕资料库保持不变。
    ''' </summary>
    Public Sub 替换弹幕(路径 As String)
        If 已释放 OrElse String.IsNullOrWhiteSpace(路径) Then Return
        If Not 是否有媒体 Then
            RaiseEvent 播放错误(Me, New 播放器错误事件参数("请先播放媒体，再加载外部弹幕。", "无法加载弹幕"))
            Return
        End If
        If Not File.Exists(路径) OrElse Not 弹幕自动加载器.是支持的弹幕文件(路径) Then
            RaiseEvent 播放错误(Me, New 播放器错误事件参数("仅可加载存在的 B 站 XML 弹幕文件。", "无法加载弹幕"))
            Return
        End If
        Dim 本次取消 As New CancellationTokenSource()
        Dim 上次取消 = Interlocked.Exchange(弹幕加载取消, 本次取消)
        上次取消?.Cancel()
        Dim 媒体路径 = 当前文件路径
        Dim 忽略 = 替换弹幕Async(Path.GetFullPath(路径), 媒体路径, 本次取消)
    End Sub

    Private Async Function 替换弹幕Async(弹幕路径 As String, 媒体路径 As String,
                                      本次取消 As CancellationTokenSource) As Task
        Try
            Dim 候选资料库 = Await 弹幕自动加载器.加载弹幕Async(弹幕路径, 本次取消.Token)
            If 本次取消.IsCancellationRequested OrElse 已释放 OrElse
                Not ReferenceEquals(弹幕加载取消, 本次取消) OrElse
                Not String.Equals(当前文件路径, 媒体路径, StringComparison.OrdinalIgnoreCase) Then Return
            ' 原子发布只能发生在完整解析和媒体身份复核之后。不得预先清空旧资料库，
            ' 否则大文件解析、损坏 XML 或连续拖入会让正在显示的弹幕瞬间消失。
            Interlocked.Exchange(当前弹幕资料库, 候选资料库)
            RaiseEvent 外部弹幕已加载(Me, New 播放器弹幕事件参数(弹幕路径, 候选资料库.数量))
        Catch ex As OperationCanceledException
            ' 更新的手动选择、媒体替换或关闭操作已经取代本次请求。
        Catch ex As Exception
            If Not 已释放 AndAlso Not 本次取消.IsCancellationRequested Then
                RaiseEvent 播放错误(Me, New 播放器错误事件参数(ex.Message, "无法加载弹幕"))
            End If
        Finally
            If ReferenceEquals(弹幕加载取消, 本次取消) Then 弹幕加载取消 = Nothing
            本次取消.Dispose()
        End Try
    End Function

    Public Sub 替换歌词(路径 As String)
        If 已释放 OrElse String.IsNullOrWhiteSpace(路径) Then Return
        If Not 是否有媒体 Then
            RaiseEvent 操作提示(Me, New 播放器操作提示事件参数(
                "请先播放纯音频媒体，再加载 LRC 外挂歌词。", True, "无法加载歌词"))
            Return
        End If
        If Not Volatile.Read(当前媒体是纯音频) Then
            RaiseEvent 操作提示(Me, New 播放器操作提示事件参数(
                "LRC 外挂歌词仅支持纯音频媒体。", True, "不支持此操作"))
            Return
        End If
        If Not File.Exists(路径) OrElse Not LRC歌词自动加载器.是支持的歌词文件(路径) Then
            RaiseEvent 操作提示(Me, New 播放器操作提示事件参数(
                "仅可加载存在的 LRC 歌词文件。", True, "无法加载歌词"))
            Return
        End If
        Dim 本次取消 As New CancellationTokenSource()
        Dim 上次取消 = Interlocked.Exchange(歌词加载取消, 本次取消)
        上次取消?.Cancel()
        Dim 媒体路径 = 当前文件路径
        Dim 忽略 = 替换歌词Async(Path.GetFullPath(路径), 媒体路径, 本次取消)
    End Sub

    Private Async Function 替换歌词Async(歌词路径 As String, 媒体路径 As String,
                                      本次取消 As CancellationTokenSource) As Task
        Try
            Dim candidate = Await LRC歌词自动加载器.加载歌词Async(歌词路径, 本次取消.Token)
            If 本次取消.IsCancellationRequested OrElse 已释放 OrElse
                Not ReferenceEquals(歌词加载取消, 本次取消) OrElse
                Not String.Equals(当前文件路径, 媒体路径, StringComparison.OrdinalIgnoreCase) Then Return
            Interlocked.Exchange(当前歌词资料, candidate)
            RaiseEvent 外部歌词已加载(Me, New 播放器歌词事件参数(candidate.路径, candidate.条目.Count))
        Catch ex As OperationCanceledException
        Catch ex As NotSupportedException
            If Not 已释放 AndAlso Not 本次取消.IsCancellationRequested Then
                RaiseEvent 操作提示(Me, New 播放器操作提示事件参数(
                    ex.Message, True, "不支持此歌词"))
            End If
        Catch ex As Exception
            If Not 已释放 AndAlso Not 本次取消.IsCancellationRequested Then
                RaiseEvent 操作提示(Me, New 播放器操作提示事件参数(
                    ex.Message, True, "无法加载歌词"))
            End If
        Finally
            If ReferenceEquals(歌词加载取消, 本次取消) Then 歌词加载取消 = Nothing
            本次取消.Dispose()
        End Try
    End Function

    Public Sub 切换播放暂停()
        Dim 目标 = 会话
        If 正在切换会话 Then Return
        If 目标 Is Nothing Then
            ' 不从“上次打开”里自动恢复网络路径：恢复动作不是用户当下的显式选择。
            If Not 媒体路径.是网络路径(最后打开文件路径) AndAlso
               光盘路径.媒体存在(最后打开文件路径) Then 打开媒体(最后打开文件路径)
            Return
        End If

        Try
            Dim 快照 = 目标.当前快照
            Select Case 快照.状态
                Case 播放状态.正在播放
                    目标.暂停()
                    ' 暂停是用户离开前的最后一个稳定时刻：立刻落一笔，不等 15 秒定时器。
                    保存当前播放进度(立即落盘:=True)
                Case 播放状态.就绪, 播放状态.已暂停, 播放状态.播放结束
                    If 快照.总时长 > TimeSpan.Zero AndAlso 快照.播放位置 >= 快照.总时长 Then
                        目标.跳转(TimeSpan.Zero)
                        ' 从片尾回到开头：旧记录已经到期，清掉，下次按"从头开始"处理。
                        记录跳转位置(TimeSpan.Zero, 快照.总时长)
                    End If
                    目标.播放()
            End Select
        Catch ex As 播放器异常
            ' 原生状态会在下一次快照刷新时收敛；连续快捷键不需要弹出提示。
        End Try
    End Sub

    Public Sub 停止()
        If 已释放 Then Return
        ' 停止会释放会话；位置必须先取出来，否则这次观看就白记了。
        保存当前播放进度(立即落盘:=True)
        Dim 取消源 = Interlocked.Exchange(会话操作取消, Nothing)
        取消源?.Cancel()
        释放当前会话()
        RaiseEvent 状态已变化(Me, EventArgs.Empty)
    End Sub

    Public Sub 相对跳转(秒数 As Integer)
        Dim 目标 = 会话
        If 目标 Is Nothing OrElse 正在切换会话 Then Return

        Try
            Dim 快照 = 目标.当前快照
            If Not 可操作(快照.状态) Then Return
            If 读取光盘状态().已打开 Then Return
            Dim 新位置 = 快照.播放位置 + TimeSpan.FromSeconds(秒数)
            If 新位置 < TimeSpan.Zero Then 新位置 = TimeSpan.Zero
            If 快照.总时长 > TimeSpan.Zero Then 新位置 = 最小时间(新位置, 快照.总时长)
            Dim 等待 = 启动跳转等待(目标, 新位置, 快照.总时长)
            Try
                目标.跳转(新位置)
            Catch
                完成跳转(等待, False)
                Throw
            End Try
        Catch ex As 播放器异常
        End Try
    End Sub

    Public Sub 跳转到位置(位置 As TimeSpan)
        Dim 目标 = 会话
        If 目标 Is Nothing OrElse 正在切换会话 OrElse 位置 < TimeSpan.Zero Then Return

        Try
            Dim 快照 = 目标.当前快照
            If 可操作(快照.状态) Then
                If 读取光盘状态().已打开 Then Return
                ' 夹取只算一次：跳转和进度记录都用同一个值，否则会把未夹取的原始位置写回进度文件。
                Dim 夹取后位置 = 限定跳转位置(位置, 快照.总时长)
                Dim 等待 = 启动跳转等待(目标, 夹取后位置, 快照.总时长)
                Try
                    目标.跳转(夹取后位置)
                Catch
                    完成跳转(等待, False)
                    Throw
                End Try
            End If
        Catch ex As 播放器异常
        End Try
    End Sub

    Friend Shared Function 限定跳转位置(位置 As TimeSpan, 总时长 As TimeSpan) As TimeSpan
        If 位置 < TimeSpan.Zero Then Throw New ArgumentOutOfRangeException(NameOf(位置))
        Return If(总时长 > TimeSpan.Zero, 最小时间(位置, 总时长), 位置)
    End Function

    ''' <summary>把当前会话的播放位置写进进度文件。定时器、暂停、跳转、换片、停止、退出都调它。
    ''' 进度不是播放的前提：任何读取/写入失败都只留一行诊断，不弹窗、不打断播放。</summary>
    ''' <param name="已完成">看到片尾后调用；下次打开从头开始。</param>
    ''' <param name="立即落盘">True 用于显式保存点，不等 10 秒合并窗口。</param>
    Public Sub 保存当前播放进度(Optional 已完成 As Boolean = False, Optional 立即落盘 As Boolean = False)
        If Not 设置.实例对象.播放进度记忆 OrElse Not 当前媒体是视频 Then Return
        Dim 目标 = 会话
        If 目标 Is Nothing Then Return
        Dim 路径 = 当前文件路径
        If String.IsNullOrWhiteSpace(路径) Then Return

        Try
            Dim 快照 = 目标.当前快照
            If 快照 Is Nothing Then Return
            Select Case 快照.状态
                Case 播放状态.空闲, 播放状态.正在打开, 播放状态.失败, 播放状态.已关闭
                    Return
            End Select
            ' 图片的 总时长 是 0；光盘是目录。两者都不该进"视频播放进度"。
            If 快照.总时长 <= TimeSpan.Zero Then Return
            播放进度存储.记录(路径, 快照.播放位置, 快照.总时长, 已完成, 立即落盘)
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
        Catch ex As Exception
        End Try
    End Sub

    ''' <summary>跳转成功后立刻记目标位置；下一次 100ms 心跳会把实际落点校正回来。</summary>
    Private Sub 记录跳转位置(位置 As TimeSpan, 总时长 As TimeSpan)
        If 总时长 <= TimeSpan.Zero OrElse Not 当前媒体是视频 Then Return
        Try
            播放进度存储.记录(当前文件路径, 位置, 总时长, 立即落盘:=True)
        Catch ex As Exception
        End Try
    End Sub

    ''' <summary>为一次用户 seek 建立看门狗。只有原生真正回报 seek/seek-keyframe
    ''' 且落点与目标一致时才写进度；超时、错误或 seek-unavailable 都保留上一可靠位置。</summary>
    Private Function 启动跳转等待(目标会话 As 播放器会话, 目标位置 As TimeSpan,
                                   总时长 As TimeSpan) As TaskCompletionSource(Of Boolean)
        If 已释放 OrElse 目标会话 Is Nothing OrElse 总时长 <= TimeSpan.Zero Then Return Nothing
        取消跳转等待()
        Dim 等待 As New TaskCompletionSource(Of Boolean)(TaskCreationOptions.RunContinuationsAsynchronously)
        跳转等待 = 等待
        跳转等待会话 = 目标会话
        跳转等待目标 = 目标位置
        跳转等待总时长 = 总时长
        Dim 本次代次 = 跳转等待代次
        等待跳转超时Async(目标会话, 本次代次, 等待)
        Return 等待
    End Function

    Private Sub 取消跳转等待()
        Dim 等待 = 跳转等待
        跳转等待 = Nothing
        跳转等待会话 = Nothing
        跳转等待代次 += 1
        等待?.TrySetResult(False)
    End Sub

    Private Sub 完成跳转(等待 As TaskCompletionSource(Of Boolean), 成功 As Boolean,
                          Optional 实际位置 As TimeSpan = Nothing)
        If 等待 Is Nothing OrElse Not ReferenceEquals(等待, 跳转等待) Then Return
        Dim 总时长 = 跳转等待总时长
        跳转等待 = Nothing
        跳转等待会话 = Nothing
        跳转等待代次 += 1
        If 成功 Then
            记录跳转位置(实际位置, 总时长)
            RaiseEvent 跳转落点已确认(Me, New 播放器跳转请求事件参数(实际位置))
        End If
        等待.TrySetResult(成功)
    End Sub

    Private Async Sub 等待跳转超时Async(目标会话 As 播放器会话, 代次 As Long,
                                        等待 As TaskCompletionSource(Of Boolean))
        Try
            Await Task.Delay(跳转超时).ConfigureAwait(True)
            If 代次 <> 跳转等待代次 OrElse Not ReferenceEquals(等待, 跳转等待) Then Return
            Dim 超时会话 = 跳转等待会话
            完成跳转(等待, False)
            If Not 已释放 AndAlso ReferenceEquals(超时会话, 会话) Then
                RaiseEvent 操作提示(Me, New 播放器操作提示事件参数("跳转超时，已保留原位置"))
            End If
        Catch ex As Exception
            Debug.WriteLine("跳转看门狗：超时处理失败（已忽略）：" & ex.GetType().Name)
        End Try
    End Sub

    ''' <summary>原生 OperationCompleted 不携带请求 id，因此同时用会话、operation
    ''' 和实际 position100ns 匹配；旧 seek 的完成事件不会误判成新目标成功。</summary>
    Private Function 尝试完成跳转(发送者 As 播放器会话, 详情JSON As String) As Boolean
        Dim 等待 = 跳转等待
        If 等待 Is Nothing OrElse Not ReferenceEquals(发送者, 跳转等待会话) Then Return False
        Try
            Using 文档 = JsonDocument.Parse(详情JSON)
                Dim 操作 As JsonElement
                If Not 文档.RootElement.TryGetProperty("operation", 操作) OrElse
                    操作.ValueKind <> JsonValueKind.String Then Return False
                Dim 名称 = 操作.GetString()
                If 名称 = "seek-unavailable" OrElse 名称 = "seek-failed" Then
                    完成跳转(等待, False)
                    Return True
                End If
                If 名称 <> "seek" AndAlso 名称 <> "seek-keyframe" Then Return False
                Dim 位置 As JsonElement
                If Not 文档.RootElement.TryGetProperty("position100ns", 位置) OrElse
                    位置.ValueKind <> JsonValueKind.Number Then Return False
                Dim 实际 = TimeSpan.FromTicks(位置.GetInt64())
                ' 播放态下核心按统一落点策略可能把普通时间跳转降级到前序
                ' 关键帧（远格式/解码路线不允许参考帧精确落地时）；此时原生
                ' 在关键帧真正呈现后才回报，直接采信实际落点并解除滑条挂起。
                Dim 关键帧落点 As Boolean = False
                Dim 落点字段 As JsonElement
                If 文档.RootElement.TryGetProperty("landing", 落点字段) AndAlso
                    落点字段.ValueKind = JsonValueKind.String Then
                    关键帧落点 = String.Equals(落点字段.GetString(), "keyframe",
                        StringComparison.OrdinalIgnoreCase)
                End If
                If 关键帧落点 Then
                    If 实际 < TimeSpan.Zero OrElse
                        (跳转等待总时长 > TimeSpan.Zero AndAlso
                         实际 > 跳转等待总时长 + TimeSpan.FromSeconds(2)) Then Return False
                Else
                    Dim 容差 = If(名称 = "seek-keyframe",
                        TimeSpan.FromSeconds(2), TimeSpan.FromMilliseconds(500))
                    If 实际 < 跳转等待目标 - 容差 OrElse 实际 > 跳转等待目标 + 容差 Then Return False
                End If
                完成跳转(等待, True, 实际)
                Return True
            End Using
        Catch ex As JsonException
        Catch ex As Exception
            Debug.WriteLine("跳转看门狗：完成匹配失败（已忽略）：" & ex.GetType().Name)
        End Try
        Return False
    End Function

    ''' <summary>用户打开媒体时的恢复位置：显式恢复位置优先；否则读进度记忆，
    ''' 并按本次实际片长再夹一次（同名文件被替换时，旧位置可能已经越过片尾）。</summary>
    Private Shared Function 解析进度恢复位置(路径 As String, 显式位置 As TimeSpan,
                                              实际总时长 As TimeSpan, 使用进度记忆 As Boolean) As TimeSpan
        If Not 使用进度记忆 Then Return 显式位置
        If Not 设置.实例对象.播放进度记忆 Then Return 显式位置
        If 显式位置 > TimeSpan.Zero Then Return 显式位置
        If 实际总时长 <= TimeSpan.Zero Then Return TimeSpan.Zero
        Try
            Return 播放进度存储.查询(路径, 实际总时长.Ticks)
        Catch ex As Exception
            Return TimeSpan.Zero
        End Try
    End Function

    Friend Function 读取输入音频峰值() As Single()
        Return 安全读取会话(Function(目标) 目标.读取输入音频峰值(), Array.Empty(Of Single)())
    End Function

    Public Function 读取光盘状态() As 光盘状态
        Try
            Return If(会话?.当前光盘状态, New 光盘状态())
        Catch ex As ObjectDisposedException
            Return New 光盘状态()
        Catch ex As 播放器异常
            Return New 光盘状态()
        End Try
    End Function

    Public Sub 光盘导航(命令 As 光盘命令, Optional 参数 As Integer = 0, Optional Y As Integer = 0)
        If 已释放 OrElse 正在切换会话 OrElse 会话 Is Nothing Then Return
        Try
            If Not 可操作(会话.当前快照.状态) Then Return
            会话.光盘导航(命令, 参数, Y)
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
            If 命令 = 光盘命令.鼠标移动 Then Return
            RaiseEvent 播放错误(Me, New 播放器错误事件参数(ex.Message, "光盘导航"))
        End Try
    End Sub

    Public Sub 逐帧(方向 As Integer)
        If 方向 <> -1 AndAlso 方向 <> 1 Then Throw New ArgumentOutOfRangeException(NameOf(方向))
        Dim 目标 = 会话
        If 目标 Is Nothing OrElse 正在切换会话 Then Return

        Try
            Dim 快照 = 目标.当前快照
            If 可操作(快照.状态) AndAlso 快照.当前视频流 >= 0 Then
                If 方向 < 0 Then 目标.上一帧() Else 目标.下一帧()
            End If
        Catch ex As 播放器异常
        End Try
    End Sub

    Public Sub 跳转到相邻关键帧(方向 As Integer)
        If 方向 <> -1 AndAlso 方向 <> 1 Then Throw New ArgumentOutOfRangeException(NameOf(方向))
        Dim 目标 = 会话
        If 目标 Is Nothing OrElse 正在切换会话 Then Return

        Try
            Dim 快照 = 目标.当前快照
            If 可操作(快照.状态) AndAlso 快照.当前视频流 >= 0 Then
                If 方向 < 0 Then 目标.上一关键帧() Else 目标.下一关键帧()
            End If
        Catch ex As 播放器异常
        End Try
    End Sub

    Public Sub 跳转到关键帧(位置 As TimeSpan)
        Dim 目标 = 会话
        If 目标 Is Nothing OrElse 正在切换会话 OrElse 位置 < TimeSpan.Zero Then Return

        Try
            Dim 快照 = 目标.当前快照
            If 可操作(快照.状态) AndAlso 快照.总时长 > TimeSpan.Zero Then
                If 读取光盘状态().已打开 Then
                    Dim 等待 = 启动跳转等待(目标, 位置, 快照.总时长)
                    Try
                        目标.跳转(位置)
                    Catch
                        完成跳转(等待, False)
                        Throw
                    End Try
                    Return
                End If
                If 目标.当前光盘状态.已打开 Then
                    If Not 目标.当前光盘状态.菜单可见 Then
                        Dim 等待 = 启动跳转等待(目标, 位置, 快照.总时长)
                        Try
                            目标.跳转(位置)
                        Catch
                            完成跳转(等待, False)
                            Throw
                        End Try
                    End If
                Else
                    Dim 等待 = 启动跳转等待(目标, 位置, 快照.总时长)
                    Try
                        目标.跳转到关键帧(位置)
                    Catch
                        完成跳转(等待, False)
                        Throw
                    End Try
                End If
            End If
        Catch ex As 播放器异常
        End Try
    End Sub

    Public Sub 选择视频流(流索引 As Integer)
        Dim 目标 = 会话
        If 已释放 OrElse 正在切换会话 OrElse 目标 Is Nothing Then Return
        Try
            Dim 信息 = 目标.当前媒体信息
            Dim 快照 = 目标.当前快照
            If Not 可操作(快照.状态) OrElse 快照.当前视频流 = 流索引 OrElse
                信息 Is Nothing OrElse Not 信息.流.Any(
                    Function(x) x.索引 = 流索引 AndAlso x.类型 = "video" AndAlso Not x.是封面图) Then Return
            目标.选择视频流(流索引)
        Catch ex As 播放器异常
            RaiseEvent 播放错误(Me, New 播放器错误事件参数(ex.Message, "无法切换视频流"))
        End Try
    End Sub

    Public Sub 选择音频流(流索引 As Integer)
        Dim 目标 = 会话
        If 已释放 OrElse 正在切换会话 OrElse 目标 Is Nothing Then Return
        Try
            Dim 信息 = 目标.当前媒体信息
            If 读取光盘状态().类型 = "bluray" Then
                Dim 音轨 = 信息?.流.Where(Function(x) x.类型 = "audio").ToArray()
                If 音轨 IsNot Nothing Then
                    Dim 编号 = Array.FindIndex(音轨, Function(x) x.索引 = 流索引)
                    If 编号 >= 0 Then 光盘导航(光盘命令.音轨, 编号 + 1)
                End If
                Return
            End If
            Dim 快照 = 目标.当前快照
            If Not 可操作(快照.状态) OrElse 快照.当前音频流 = 流索引 OrElse
                信息 Is Nothing OrElse Not 信息.流.Any(
                    Function(x) x.索引 = 流索引 AndAlso x.类型 = "audio") Then Return
            目标.选择音频流(流索引)
        Catch ex As 播放器异常
            RaiseEvent 播放错误(Me, New 播放器错误事件参数(ex.Message, "无法切换音频流"))
        End Try
    End Sub

    Public Sub 设置播放速度(速度 As Double)
        If Not Double.IsFinite(速度) OrElse 速度 < 0.1R OrElse 速度 > 5.0R Then
            Throw New ArgumentOutOfRangeException(NameOf(速度))
        End If
        Dim 旧速度 = 当前播放速度
        当前播放速度 = 速度
        会话?.设置播放速度(速度)
        If 旧速度 <> 速度 Then RaiseEvent 播放速度已变化(Me, EventArgs.Empty)
    End Sub

    Public Sub 设置音量(音量值 As Single)
        当前音量 = Math.Clamp(音量值, 0.0F, 1.0F)
        If 当前音量 > 0 Then 已静音 = False
        应用音量()
    End Sub

    Public Sub 切换静音()
        已静音 = Not 已静音
        应用音量()
    End Sub

    ''' <summary>当前媒体是否允许切换解码器：静图仅在内核判定其可硬解时放行
    ''' （PNG/BMP 等无 hw_config 的格式锁定 CPU，切换入口失效）。</summary>
    Public ReadOnly Property 当前媒体允许切换解码器 As Boolean
        Get
            Dim 信息 = 安全读取媒体信息()
            Return 信息 Is Nothing OrElse Not 信息.是静态图片 OrElse 信息.是硬件可解码
        End Get
    End Property

    Public Function 切换解码器() As String
        If 已释放 OrElse 正在切换会话 Then Return String.Empty
        ' 内核权威判定兜底：不支持 GPU 解码的静图无论怎么点都在 CPU。
        Dim 锁定信息 = 安全读取媒体信息()
        If 锁定信息 IsNot Nothing AndAlso 锁定信息.是静态图片 AndAlso Not 锁定信息.是硬件可解码 Then
            RaiseEvent 状态已变化(Me, EventArgs.Empty)
            Return String.Empty
        End If
        ' 目标必须从“眼前实际的解码器”翻，而不是从上次请求翻。内核把 GPU
        ' 回退到 CPU 后，用户偏好仍是 GPU；若按偏好算，第一次点击会再次请求
        ' CPU（当前已经是 CPU），表现成按钮没反应，第二次才真正请求 GPU。
        Dim 快照 = 安全读取快照()
        Dim 基准解码器 = If(快照 IsNot Nothing, 快照.解码器, 当前解码器)
        Dim 新解码器 = If(基准解码器 = 解码模式.CPU, 解码模式.GPU, 解码模式.CPU)
        If 会话 Is Nothing OrElse String.IsNullOrEmpty(当前文件路径) Then
            用户解码器偏好 = 新解码器
            当前解码器 = 新解码器
            RaiseEvent 状态已变化(Me, EventArgs.Empty)
            Return 解码器说明(当前解码器)
        End If

        If 快照 Is Nothing Then Return String.Empty
        用户解码器偏好 = 新解码器
        切换媒体会话(当前文件路径, 新解码器, 快照.播放位置,
            快照.状态 = 播放状态.正在播放, 快照.当前视频流, 快照.当前音频流, True)
        Return 解码器说明(新解码器)
    End Function

    Public Sub 切换HDR模式()
        Dim 目标 = 会话
        Dim 快照 = 安全读取快照()
        If 已释放 OrElse 正在切换会话 OrElse 目标 Is Nothing OrElse 快照 Is Nothing OrElse
            Not 可操作(快照.状态) OrElse Not 是有效HDR源(快照) Then Return

        ' 循环基点用快照的实际档：SDR 屏上请求真实HDR 会被内核降级成映射SDR，
        ' 若从请求值起算，第一次点击的新档恰好等于眼前这档，表现为"点了没反应"。
        Dim 新模式 = CType((CInt(快照.实际色彩模式) + 1) Mod 3, 色彩输出模式)
        Try
            目标.设置色彩模式(新模式, 当前SDR峰值尼特, 取得HDR输出峰值参数(新模式),
                         SDR纸白尼特, 强制HDR输出)
            当前色彩输出 = 新模式
            HDR色彩输出偏好 = 新模式
            HDR模式已手动选择 = True
            If 新模式 = 色彩输出模式.峰值映射HDR Then 用户请求过HDR = True
            RaiseEvent 状态已变化(Me, EventArgs.Empty)
            ' 设置色彩模式会排入原生播放线程；此刻的快照仍可能是切换前的 SDR 状态。
            ' 等待色彩模式变化事件后，再基于新快照给出最终提示，避免把已成功的 HDR 误报为回退。
        Catch ex As 播放器异常
            RaiseEvent 播放错误(Me, New 播放器错误事件参数(ex.Message, "无法切换 HDR 模式"))
        End Try
    End Sub

    Private Shared Function 自动HDR目标模式() As 色彩输出模式
        Return If(设置.实例对象.自动切换到真实HDR高亮, 色彩输出模式.峰值映射HDR, 色彩输出模式.映射到SDR)
    End Function

    Friend Sub 应用自动HDR模式设置()
        HDR模式已手动选择 = False
        HDR色彩输出偏好 = 自动HDR目标模式()
        用户请求过HDR = False
        强制HDR输出 = False
        Dim 目标 = 会话
        If 目标 Is Nothing Then 当前色彩输出 = HDR色彩输出偏好
        Dim 快照 = 安全读取快照()
        If 已释放 OrElse 正在切换会话 OrElse 目标 Is Nothing OrElse 快照 Is Nothing OrElse
            Not 可操作(快照.状态) OrElse Not 是有效HDR源(快照) Then Return
        Try
            目标.设置色彩模式(HDR色彩输出偏好, 当前SDR峰值尼特,
                取得HDR输出峰值参数(HDR色彩输出偏好), SDR纸白尼特, False)
            当前色彩输出 = HDR色彩输出偏好
            RaiseEvent 状态已变化(Me, EventArgs.Empty)
        Catch ex As 播放器异常
            RaiseEvent 播放错误(Me, New 播放器错误事件参数(ex.Message, "无法应用自动 HDR 设置"))
        End Try
    End Sub

    Friend Sub 应用音频响度设置()
        If 已释放 Then Return
        Try
            会话?.设置音频响度(设置.实例对象)
        Catch ex As Exception
            RaiseEvent 播放错误(Me, New 播放器错误事件参数(ex.Message, "无法应用音频响度设置"))
        End Try
    End Sub

    Friend Sub 应用音频效果设置()
        If 已释放 OrElse 会话 Is Nothing Then Return
        Try
            Dim 配置 = 设置.实例对象
            会话.设置音频效果(配置.启用空间音频, 配置.启用单声道音频)
        Catch ex As 播放器异常
            RaiseEvent 播放错误(Me, New 播放器错误事件参数(ex.Message, "无法应用音频效果设置"))
        End Try
        ' 总开关刚动过，插槽可能刚装上或刚撤下，策略要跟着重放一遍。
        同步双耳策略()
    End Sub

    ''' <summary>读一次双耳状态。会话缺席时给"不可用"，控件据此隐藏。</summary>
    Friend Function 读取双耳状态() As 双耳状态
        If 已释放 OrElse 会话 Is Nothing Then Return 双耳状态.不可用
        Return 会话.读取双耳状态()
    End Function

    ''' <summary>把持久化的强制策略折算成实际下发的策略。端点形态与当时强制的不
    ''' 同就回落到"自动"——否则在 USB DAC 上强开的双耳会跟着用户跑到 HDMI 输出上。
    ''' 状态里的形态来自内核回读，不是宿主自己猜的。</summary>
    Friend Function 折算双耳策略(状态 As 双耳状态) As 双耳策略
        Dim 配置 = 设置.实例对象
        If 配置.双耳策略选项 = CInt(双耳策略.自动) Then Return 双耳策略.自动
        If CUInt(配置.双耳策略形态) <> 状态.端点形态 Then Return 双耳策略.自动
        Return CType(配置.双耳策略选项, 双耳策略)
    End Function

    ''' <summary>把折算后的策略下发给内核。幂等：目标与内核现值相同就不发命令。
    ''' 打开媒体后要再走一遍——渲染器此时才真正打开端点，形态只有那时才有值。</summary>
    Friend Sub 同步双耳策略()
        If 已释放 OrElse 会话 Is Nothing Then Return
        Dim 状态 = 读取双耳状态()
        Dim 目标 = 折算双耳策略(状态)
        If 状态.策略 = 目标 Then Return
        Try
            会话.设置双耳策略(CUInt(目标))
        Catch ex As 播放器异常
            RaiseEvent 播放错误(Me, New 播放器错误事件参数(ex.Message, "无法应用双耳空间音频设置"))
        End Try
    End Sub

    ''' <summary>底部徽章的一次点击。已强制 ⇒ 回到自动；自动 ⇒ 压成"与现状相反"
    ''' 的那一档，并记下当时的端点形态作为适用条件。返回是否真的改了。</summary>
    Friend Function 切换双耳模式() As Boolean
        If 已释放 OrElse 会话 Is Nothing Then Return False
        Dim 状态 = 读取双耳状态()
        If Not 状态.可用 Then Return False
        Dim 配置 = 设置.实例对象
        If 折算双耳策略(状态) <> 双耳策略.自动 Then
            配置.双耳策略选项 = CInt(双耳策略.自动)
            配置.双耳策略形态 = 0
        Else
            配置.双耳策略选项 = If(状态.期望双耳,
                CInt(双耳策略.强制立体声), CInt(双耳策略.强制双耳))
            配置.双耳策略形态 = CInt(状态.端点形态)
        End If
        同步双耳策略()
        RaiseEvent 状态已变化(Me, EventArgs.Empty)
        Return True
    End Function

    ''' <summary>按明确策略设置双耳（音频输出徽章三态用）：自动 / 强制双耳 / 强制立体声。
    ''' 与 切换双耳模式 同一条持久化路径：形态记当前端点，端点一变就折算回自动。</summary>
    Friend Sub 设置双耳策略(策略 As 双耳策略)
        If 已释放 OrElse 会话 Is Nothing Then Return
        Dim 状态 = 读取双耳状态()
        If Not 状态.可用 Then Return
        Dim 配置 = 设置.实例对象
        配置.双耳策略选项 = CInt(策略)
        配置.双耳策略形态 = If(策略 = 双耳策略.自动, 0, CInt(状态.端点形态))
        同步双耳策略()
        RaiseEvent 状态已变化(Me, EventArgs.Empty)
    End Sub

    ''' <summary>音频输出徽章的直通态：写三态偏好并立即下发。独占模式由调用方先切好，
    ''' 内核是否真的接管由快照回读决定（模块/端点不支持时会留在解码路径）。</summary>
    Friend Sub 设置音频直通偏好(模式 As 音频直通模式)
        If 已释放 Then Return
        设置.实例对象.音频直通选项 = CInt(模式)
        应用音频直通设置()
    End Sub

    ''' <summary>设置页 / 音频输出徽章 → 音频直通三态的接线（Form设置_设备与性能 / Form1 →
    ''' 本方法 → 会话.设置音频直通模式）。会话侧负责表的钉入/撤下与内核偏好；这里补一条
    ''' 人话：直通要整轨接管并抢 WASAPI 独占，独占未开且偏好≠关时提前说明，免得用户以
    ''' 为"开了没效果"。内核对"同值重设"回 InvalidArgument（SetMode 只在变化时报真），
    ''' 所以先读内核现值，相同就不发——设置页与徽章两条路都幂等。</summary>
    Friend Sub 应用音频直通设置()
        If 已释放 Then Return
        Dim 模式 = Math.Clamp(设置.实例对象.音频直通选项, 0, 2)
        Try
            If 会话 IsNot Nothing AndAlso 会话.读取音频直通状态().模式 = CUInt(模式) Then Return
        Catch
            ' 回读失败就照旧下发，让内核当裁判。
        End Try
        Try
            会话?.设置音频直通模式(CUInt(模式))
        Catch ex As 播放器异常
            RaiseEvent 播放错误(Me, New 播放器错误事件参数(ex.Message, "无法应用音频直通设置"))
            Return
        End Try
        If 模式 <> CInt(音频直通模式.关) AndAlso 当前WASAPI模式 <> WASAPI共享模式.独占 Then
            RaiseEvent 操作提示(Me, New 播放器操作提示事件参数(
                "音频源码直通需要 WASAPI 独占模式。当前为共享模式，直通不会接管；" &
                "请在设置中开启独占输出后再播放相应片源。"))
        End If
    End Sub

    ''' <summary>信息图层的直通行文本：接管时原样显示模块注入的显示名；模块没给名称
    ''' 时退回中性“已接管”，不造格式身份名。未接管返回空串（那一行不出现）。</summary>
    Friend Function 音频直通图层文本() As String
        If 已释放 OrElse 会话 Is Nothing Then Return String.Empty
        Try
            Dim 状态 = 会话.读取音频直通状态()
            Return 直通图层文本(状态.生效, 状态.名称)
        Catch
            Return String.Empty
        End Try
    End Function

    ''' <summary>直通行的纯映射：生效=0 ⇒ 空串；模块给了显示名就原样返回；模块没给
    ''' 名称时只报宿主中性的“已接管”状态，不造编解码名/格式身份名。宿主不解释模块
    ''' 文本，也不把这一行直接藏掉。</summary>
    Friend Shared Function 直通图层文本(生效 As Integer, 模块名 As String) As String
        If 生效 = 0 Then Return String.Empty
        If String.IsNullOrWhiteSpace(模块名) Then Return "已接管"
        Return 模块名.Trim()
    End Function

    ''' <summary>把当前默认蓝牙端点的协议区间换算成内核音频时间线偏移。
    ''' 只在值真正变化时下发；新会话由 会话_打开完成 调用，播放中由主窗体 500ms 轮询调用。</summary>
    Friend Sub 应用蓝牙音频延迟(Optional 端点 As 蓝牙音频信息 = Nothing)
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing OrElse Not 是否有媒体 Then
            蓝牙补偿信息行 = String.Empty
            Return
        End If
        Try
            Dim 配置 = 设置.实例对象
            Dim 信息 = If(配置.蓝牙低延迟模式, If(端点, 蓝牙音频检测器.检测默认输出()), 蓝牙音频信息.非蓝牙)
            Dim 刷新率 = If(信息.是蓝牙 AndAlso 信息.已连接, 蓝牙音频检测器.取刷新率(输出窗口提供器()), 0.0)
            Dim 补偿 = 蓝牙音频延迟策略.计算补偿100纳秒(
                配置.蓝牙低延迟模式, 信息, 刷新率, 配置.蓝牙额外提前量毫秒,
                CType(配置.蓝牙音频编码, 蓝牙音频编码))
            If 补偿 = 上次蓝牙补偿100纳秒 Then
                蓝牙补偿信息行 = 生成蓝牙补偿信息行(配置, 信息)
                Return
            End If
            If 补偿 = 0 AndAlso 上次蓝牙补偿100纳秒 = Long.MinValue Then
                上次蓝牙补偿100纳秒 = 0
                蓝牙补偿信息行 = 生成蓝牙补偿信息行(配置, 信息)
                Return
            End If
            目标.设置音频延迟(TimeSpan.FromTicks(补偿))
            上次蓝牙补偿100纳秒 = 补偿
            蓝牙补偿信息行 = 生成蓝牙补偿信息行(配置, 信息)
        Catch ex As Exception
            蓝牙补偿信息行 = String.Empty
        End Try
    End Sub

    Friend Shared Function 生成蓝牙补偿信息行(配置 As 设置, 信息 As 蓝牙音频信息) As String
        If Not 配置.蓝牙低延迟模式 OrElse Not 信息.是蓝牙 OrElse Not 信息.已连接 Then Return String.Empty
        Dim 手动 = 配置.蓝牙额外提前量毫秒
        Return $"{信息.显示设备名称}   {信息.显示协议名称}" &
            If(手动 = 0, String.Empty, $"   手动补偿 {手动:+0;-0} ms")
    End Function

    Public Sub 强制开启HDR模式()
        Dim 目标 = 会话
        Dim 快照 = 安全读取快照()
        If 已释放 OrElse 正在切换会话 OrElse 目标 Is Nothing OrElse 快照 Is Nothing OrElse
            Not 可操作(快照.状态) OrElse Not 是有效HDR源(快照) OrElse
            当前色彩输出 <> 色彩输出模式.峰值映射HDR OrElse 强制HDR输出 Then Return

        强制HDR输出 = True
        Try
            目标.设置色彩模式(色彩输出模式.峰值映射HDR, 当前SDR峰值尼特,
                         取得HDR输出峰值参数(色彩输出模式.峰值映射HDR), SDR纸白尼特, True)
        Catch ex As 播放器异常
            强制HDR输出 = False
            RaiseEvent 播放错误(Me, New 播放器错误事件参数(ex.Message, "无法强制开启 HDR 模式"))
        End Try
    End Sub

    Public Sub 设置HDR峰值亮度(value As Single)
        If Not Single.IsFinite(value) OrElse value < 0 OrElse value > 10000 Then
            Throw New ArgumentOutOfRangeException(NameOf(value))
        End If
        当前HDR输出峰值尼特 = value
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing OrElse 当前色彩输出 <> 色彩输出模式.峰值映射HDR Then Return
        Try
            目标.设置色彩模式(当前色彩输出, 当前SDR峰值尼特,
                         取得HDR输出峰值参数(当前色彩输出), SDR纸白尼特, 强制HDR输出)
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
            RaiseEvent 播放错误(Me, New 播放器错误事件参数(ex.Message, "无法应用 HDR 峰值亮度"))
        End Try
    End Sub

    Public Sub 设置SDR峰值亮度(value As Single)
        If Not Single.IsFinite(value) OrElse value <= 0 OrElse value > 10000 Then
            Throw New ArgumentOutOfRangeException(NameOf(value))
        End If
        当前SDR峰值尼特 = value
        Dim 目标 = 会话
        If 已释放 OrElse 目标 Is Nothing Then Return
        Try
            目标.设置色彩模式(当前色彩输出, 当前SDR峰值尼特,
                         取得HDR输出峰值参数(当前色彩输出), SDR纸白尼特, 强制HDR输出)
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
            RaiseEvent 播放错误(Me, New 播放器错误事件参数(ex.Message, "无法应用 SDR 映射亮度"))
        End Try
    End Sub

    Public Sub 重绑输出窗口()
        If 已释放 OrElse 会话 Is Nothing Then Return
        Dim 窗口 = 输出窗口提供器()
        Try
            会话.设置输出窗口(窗口)
        Catch ex As 播放器异常
            ' 视频宿主重建期间可能暂时没有有效句柄；DXGI 也会在旧 flip chain 尚未
            ' retire 完时拒绝 CreateSwapChainForHwnd（内核 PlayerSession 的注释自证）。
            ' 两者都是一瞬间的事：原样立刻重试一次，多数情况第二次就成。
            ' 重试仍失败必须上报——静默吞掉会让用户面对一个没有画面的窗口且得不到
            ' 任何解释（切解码器/切文件后"黑屏中断"的现场就是这么来的）。
            Try
                会话.设置输出窗口(窗口)
            Catch ex2 As 播放器异常
                RaiseEvent 播放错误(Me, New 播放器错误事件参数(
                    $"无法把视频输出绑定到窗口（{ex2.Message}）。画面可能保持黑屏，可尝试重新打开文件或重启播放器。",
                    "视频输出绑定失败"))
            End Try
        End Try
    End Sub

    Public Sub 设置窗口移动状态(启用 As Boolean)
        If 已释放 OrElse 会话 Is Nothing Then Return
        Try
            会话.设置窗口移动状态(启用)
        Catch ex As ObjectDisposedException
        Catch ex As 播放器异常
        End Try
    End Sub


    ''' <summary>切换端点共享/独占模式。原生层仅重建音频渲染器，保留当前媒体和流选择。</summary>
    Public Sub 切换WASAPI模式()
        Dim 目标 = 会话
        Dim 快照 = 安全读取快照()
        If 已释放 OrElse 正在切换会话 OrElse 目标 Is Nothing OrElse 快照 Is Nothing OrElse
            Not 可操作(快照.状态) Then Return
        Dim 新模式 = If(当前WASAPI模式 = WASAPI共享模式.共享, WASAPI共享模式.独占, WASAPI共享模式.共享)
        Try
            目标.设置WASAPI独占模式(新模式 = WASAPI共享模式.独占)
            ' 这是用户的目标模式。先同步记录，设备事件会在成功或回退后
            ' 再校正实际模式，也避免紧接着打开文件时仍按旧共享状态处理。
            当前WASAPI模式 = 新模式
            RaiseEvent 状态已变化(Me, EventArgs.Empty)
        Catch ex As 播放器异常
            RaiseEvent 播放错误(Me, New 播放器错误事件参数(ex.Message, "无法切换 WASAPI 模式"))
        End Try
    End Sub

    Private Sub 切换媒体会话(路径 As String, 解码器 As 解码模式, 恢复位置 As TimeSpan,
                              恢复播放 As Boolean, 视频流 As Integer, 音频流 As Integer,
                              Optional 保留已加载字幕 As Boolean = False,
                              Optional 使用进度记忆 As Boolean = False)
        后台任务.观察(切换媒体会话Async(路径, 解码器, 恢复位置, 恢复播放, 视频流, 音频流,
                                      保留已加载字幕, 使用进度记忆))
    End Sub

    Private Async Function 切换媒体会话Async(路径 As String, 解码器 As 解码模式, 恢复位置 As TimeSpan,
                                              恢复播放 As Boolean, 视频流 As Integer, 音频流 As Integer,
                                              保留已加载字幕 As Boolean,
                                              Optional 使用进度记忆 As Boolean = False,
                                              Optional 打开尺寸策略 As 视频打开尺寸策略? = Nothing) As Task
        ' 旧会话的读数只有接管前才拿得到。先把旧媒体最后位置落盘；
        ' 失败回退时旧会话仍在播，这笔记录不会造成任何状态变化。
        If 会话 IsNot Nothing Then 保存当前播放进度(立即落盘:=True)
        取消外部音频加载()
        Dim 此次取消 As New CancellationTokenSource()
        Dim 上次取消 = Interlocked.Exchange(会话操作取消, 此次取消)
        上次取消?.Cancel()

        Try
            Await 会话操作锁.WaitAsync(此次取消.Token)
        Catch ex As OperationCanceledException
            If ReferenceEquals(会话操作取消, 此次取消) Then 会话操作取消 = Nothing
            此次取消.Dispose()
            Return
        End Try

        Dim 候选会话 As 播放器会话 = Nothing
        Dim 原会话 = 会话
        Dim 原光盘状态 = If(原会话 IsNot Nothing AndAlso String.Equals(当前文件路径, 路径, StringComparison.OrdinalIgnoreCase),
                         原会话.当前光盘状态, Nothing)
        Dim 保留WASAPI模式 = 当前WASAPI模式
        Dim 已临时释放独占 = False
        Dim 打开异常 As Exception = Nothing
        Dim 性能选项 As New 播放性能选项(设置.实例对象)
        Try
            Try
                If 已释放 OrElse 此次取消.IsCancellationRequested Then Return
                正在切换会话 = True
                RaiseEvent 状态已变化(Me, EventArgs.Empty)

                ' 同一解码配置下原生会话支持原位重开。它会在自己的命令队列中
                ' 先关闭旧媒体并保留输出链，避免候选会话和音频设备重复初始化。
                If 原会话 IsNot Nothing AndAlso 当前会话解码器配置 = 解码器 AndAlso
                    当前会话性能选项.Equals(性能选项) Then
                    Dim 原位事件已移除 = False
                    Dim 原位目标色彩输出 = If(
                        String.Equals(当前文件路径, 路径, StringComparison.OrdinalIgnoreCase),
                        当前色彩输出, If(HDR模式已手动选择, HDR色彩输出偏好, 自动HDR目标模式()))
                    Try
                        Await Task.Run(Sub() 原会话.丢弃音频输出())
                        移除会话事件(原会话)
                        原位事件已移除 = True
                        Await 原会话.打开Async(路径, 此次取消.Token)
                        此次取消.Token.ThrowIfCancellationRequested()

                        Dim 原位初始快照 = 原会话.当前快照
                        Dim 原位媒体信息 = 原会话.当前媒体信息
                        Dim 原位请求色彩输出 = 原位初始快照.请求色彩模式
                        If 是有效HDR源(原位初始快照) AndAlso
                            原位请求色彩输出 <> 原位目标色彩输出 Then
                            原会话.设置色彩模式(原位目标色彩输出, 当前SDR峰值尼特,
                                取得HDR输出峰值参数(原位目标色彩输出), SDR纸白尼特, 强制HDR输出)
                            原位请求色彩输出 = 原位目标色彩输出
                        End If
                        Dim 原位是纯音频 = 原位媒体信息.流.Any(
                            Function(x) String.Equals(x.类型, "audio", StringComparison.OrdinalIgnoreCase)) AndAlso
                            Not 原位媒体信息.流.Any(
                                Function(x) String.Equals(x.类型, "video", StringComparison.OrdinalIgnoreCase) AndAlso
                                            Not x.是封面图)
                        Dim 原位包含封面 = 原位是纯音频 AndAlso 原位媒体信息.流.Any(
                            Function(x) String.Equals(x.类型, "video", StringComparison.OrdinalIgnoreCase) AndAlso x.是封面图)
                        恢复流选择(原会话, 原位媒体信息, 视频流, 音频流)
                        Dim 原位恢复位置 = 解析进度恢复位置(路径, 恢复位置, 原位初始快照.总时长,
                            使用进度记忆 AndAlso 有视频轨(原位媒体信息))
                        Dim 原位已恢复进度 As TimeSpan? = Nothing
                        If 原位恢复位置 > TimeSpan.Zero Then 原位已恢复进度 = 原位恢复位置
                        Await 恢复媒体位置Async(原会话, 原光盘状态, 原位恢复位置, 原位初始快照.总时长, 此次取消.Token)
                        Dim 原位快照 = 原会话.当前快照
                        Dim 原位保留当前字幕 = 保留已加载字幕 AndAlso
                            String.Equals(当前文件路径, 路径, StringComparison.OrdinalIgnoreCase)
                        If Not 原位保留当前字幕 Then
                            释放当前字幕()
                            释放当前弹幕()
                            释放当前歌词()
                        End If
                        会话 = 原会话
                        当前文件路径 = 路径
                        最后打开文件路径 = 路径
                        Volatile.Write(当前媒体是纯音频, 原位是纯音频)
                        Volatile.Write(当前音乐包含封面, 原位包含封面)
                        当前解码器 = 原位快照.解码器
                        当前色彩输出 = 原位请求色彩输出
                        添加会话事件(原会话)
                        原位事件已移除 = False
                        重绑输出窗口()
                        If 恢复播放 Then 会话.播放()

                        正在切换会话 = False
                        If AI字幕已启用 Then 关闭光盘字幕()
                        RaiseEvent 媒体已打开(Me,
                            New 播放器媒体事件参数(当前文件路径, 原位媒体信息, 原位快照, 原位保留当前字幕,
                                                   原位已恢复进度, 打开尺寸策略))
                        开始自动加载外部音频(当前文件路径)
                        If Not 原位保留当前字幕 Then
                            开始自动加载字幕(当前文件路径)
                            开始自动加载弹幕(当前文件路径)
                            开始自动加载歌词(当前文件路径)
                        End If
                        RaiseEvent 状态已变化(Me, EventArgs.Empty)
                        Return
                    Catch ex As OperationCanceledException
                        If ReferenceEquals(会话, 原会话) Then 释放当前会话()
                        Return
                    Catch ex As Exception
                        If ReferenceEquals(会话, 原会话) Then 释放当前会话()
                        If Not 已释放 AndAlso Not 此次取消.IsCancellationRequested Then
                            RaiseEvent 播放错误(Me, New 播放器错误事件参数(ex.Message, "无法播放媒体"))
                        End If
                        Return
                    Finally
                        If 原位事件已移除 AndAlso ReferenceEquals(会话, 原会话) Then
                            添加会话事件(原会话)
                        End If
                    End Try
                End If

                ' Windows 不允许另一个客户端在当前端点仍被旧会话独占时初始化。
                ' 先让旧会话回到共享以保留其媒体作为失败回退；候选成功后释放
                ' 旧会话，再把新会话切回用户选择的独占模式。
                If 原会话 IsNot Nothing Then
                    ' This is the transition boundary: do not create another
                    ' endpoint client until the old device buffer is confirmed
                    ' stopped. A failed discard aborts the switch instead of
                    ' allowing old and new audio to overlap.
                    Await Task.Run(Sub() 原会话.丢弃音频输出())
                End If
                If 保留WASAPI模式 = WASAPI共享模式.独占 AndAlso 原会话 IsNot Nothing Then
                    Await 设置会话WASAPI模式Async(原会话, False, 此次取消.Token)
                    已临时释放独占 = True
                    当前WASAPI模式 = 保留WASAPI模式
                End If

                ' HDR 输出策略属于播放器偏好。新片源沿用该策略；如果新片源是
                ' SDR，会由播放器会话按源类型安全地收敛回 SDR 映射。
                Dim 候选色彩输出 = If(
                String.Equals(当前文件路径, 路径, StringComparison.OrdinalIgnoreCase),
                当前色彩输出, If(HDR模式已手动选择, HDR色彩输出偏好, 自动HDR目标模式()))
                候选会话 = Await Task.Run(
                    Function() 创建会话(解码器, 候选色彩输出, 性能选项),
                    此次取消.Token)
                候选会话.设置音量(当前音量, 已静音)
                候选会话.设置播放速度(当前播放速度)
                Await 候选会话.打开Async(路径, 此次取消.Token)
                此次取消.Token.ThrowIfCancellationRequested()
                Dim 初始快照 = 候选会话.当前快照
                Dim 媒体信息 = 候选会话.当前媒体信息
                Dim 候选是纯音频 = 媒体信息.流.Any(
                Function(x) String.Equals(x.类型, "audio", StringComparison.OrdinalIgnoreCase)) AndAlso
                Not 媒体信息.流.Any(
                    Function(x) String.Equals(x.类型, "video", StringComparison.OrdinalIgnoreCase) AndAlso
                                Not x.是封面图)
                Dim 候选包含封面 = 候选是纯音频 AndAlso 媒体信息.流.Any(
                Function(x) String.Equals(x.类型, "video", StringComparison.OrdinalIgnoreCase) AndAlso x.是封面图)
                恢复流选择(候选会话, 媒体信息, 视频流, 音频流)
                Dim 候选恢复位置 = 解析进度恢复位置(路径, 恢复位置, 初始快照.总时长,
                    使用进度记忆 AndAlso 有视频轨(媒体信息))
                Dim 候选已恢复进度 As TimeSpan? = Nothing
                If 候选恢复位置 > TimeSpan.Zero Then 候选已恢复进度 = 候选恢复位置
                Await 恢复媒体位置Async(候选会话, 原光盘状态, 候选恢复位置, 初始快照.总时长, 此次取消.Token)
                Dim 快照 = 候选会话.当前快照

                Dim 保留当前字幕 = 保留已加载字幕 AndAlso
                String.Equals(当前文件路径, 路径, StringComparison.OrdinalIgnoreCase)
                释放当前会话(保留当前字幕)
                已临时释放独占 = False
                会话 = 候选会话
                已报告接口拒绝 = False
                候选会话 = Nothing
                当前文件路径 = 路径
                最后打开文件路径 = 路径
                Volatile.Write(当前媒体是纯音频, 候选是纯音频)
                Volatile.Write(当前音乐包含封面, 候选包含封面)
                当前会话解码器配置 = 解码器
                当前会话性能选项 = 性能选项
                当前解码器 = 快照.解码器
                当前色彩输出 = 快照.请求色彩模式
                添加会话事件(会话)
                If 保留WASAPI模式 = WASAPI共享模式.独占 Then
                    Try
                        Await 设置会话WASAPI模式Async(会话, True, 此次取消.Token)
                    Catch ex As 播放器异常
                        ' 原生层已经恢复共享模式并通过会话错误事件报告原因；
                        ' 新媒体仍可继续按共享模式播放。
                    Catch ex As TimeoutException
                        ' 模式确认超时不应阻止已经打开的新媒体继续播放。
                        RaiseEvent 播放错误(Me,
                        New 播放器错误事件参数(ex.Message, "无法确认 WASAPI 独占模式"))
                    End Try
                End If
                重绑输出窗口()
                If 恢复播放 Then 会话.播放()
                ' Long 4K HDR seeks are reliable only after the decoder is already
                ' playing and the output window belongs to this session.  The old
                ' pre-Play seek could sit forever at the resume position.
                If 候选恢复位置 > TimeSpan.Zero AndAlso
                   (原光盘状态 Is Nothing OrElse Not 原光盘状态.已打开) Then
                    Await Task.Delay(120, 此次取消.Token)
                    会话.跳转(最小时间(候选恢复位置, If(快照.总时长 > TimeSpan.Zero,
                                                    快照.总时长, 候选恢复位置)))
                End If

                ' “媒体已打开”是可操作边界。事件处理器可能立即切换色彩、音轨或跳转，
                ' 因而不能等到 Finally 才清除切换标记，否则首个操作会被静默忽略。
                正在切换会话 = False
                If AI字幕已启用 Then 关闭光盘字幕()
                RaiseEvent 媒体已打开(Me,
                New 播放器媒体事件参数(当前文件路径, 媒体信息, 快照, 保留当前字幕, 候选已恢复进度, 打开尺寸策略))
                开始自动加载外部音频(当前文件路径)
                If Not 保留当前字幕 Then
                    开始自动加载字幕(当前文件路径)
                    开始自动加载弹幕(当前文件路径)
                    开始自动加载歌词(当前文件路径)
                End If
                RaiseEvent 状态已变化(Me, EventArgs.Empty)
            Catch ex As OperationCanceledException
                ' 新请求或停止操作会主动取消当前打开过程。
            Catch ex As Exception
                打开异常 = ex
            End Try
            If 已临时释放独占 Then Await 尝试恢复独占Async(原会话)
            If 打开异常 IsNot Nothing AndAlso 恢复播放 AndAlso
                原会话 IsNot Nothing AndAlso
                Not 已释放 AndAlso ReferenceEquals(会话, 原会话) Then
                Try
                    原会话.播放()
                Catch ex As 播放器异常
                End Try
                ' 候选会话在打开时就把注入泵从旧会话手上接管过去了（泵是进程级单例，
                ' 一个进程只有一份）。候选随后被释放、泵随之归零 —— 既然回退到旧会话
                ' 继续播，就得把它的通路重新拉起来，否则画面还在、信息图层再没有读数。
                Try
                    原会话.唤醒色彩变换通路()
                Catch ex As Exception
                    ' 通路唤醒失败不影响回退播放本身；信息图层按空值显示。
                End Try
            End If
            If 打开异常 IsNot Nothing AndAlso Not 已释放 AndAlso
                Not 此次取消.IsCancellationRequested Then
                RaiseEvent 播放错误(Me, New 播放器错误事件参数(打开异常.Message, "无法播放媒体"))
            End If
        Finally
            候选会话?.释放()
            正在切换会话 = False
            会话操作锁.Release()
            If ReferenceEquals(会话操作取消, 此次取消) Then 会话操作取消 = Nothing
            此次取消.Dispose()
            RaiseEvent 状态已变化(Me, EventArgs.Empty)
        End Try
    End Function

    Private Async Function 设置会话WASAPI模式Async(目标 As 播放器会话, 独占 As Boolean,
                                                   取消标记 As CancellationToken) As Task
        Dim 完成源 As New TaskCompletionSource(Of Boolean)(TaskCreationOptions.RunContinuationsAsynchronously)
        Dim 设备处理 As EventHandler(Of 播放器事件参数) =
            Sub(sender, e)
                Try
                    Using 文档 = JsonDocument.Parse(e.详情JSON)
                        Dim 模式值 As JsonElement
                        If 文档.RootElement.TryGetProperty("exclusive", 模式值) AndAlso
                            模式值.GetBoolean() = 独占 Then 完成源.TrySetResult(True)
                        Dim 回退值 As JsonElement
                        If 独占 AndAlso 文档.RootElement.TryGetProperty("exclusiveFallback", 回退值) AndAlso
                            回退值.GetBoolean() Then
                            Dim 原因值 As JsonElement
                            Dim 原因 = If(文档.RootElement.TryGetProperty("reason", 原因值) AndAlso
                                        原因值.ValueKind = JsonValueKind.String,
                                        原因值.GetString(), "音频端点拒绝了独占模式，已继续使用共享模式。")
                            完成源.TrySetException(New 播放器异常(-1, 原因))
                        End If
                    End Using
                Catch
                End Try
            End Sub
        Dim 错误处理 As EventHandler(Of 播放器事件参数) =
            Sub(sender, e)
                If e.详情JSON.Contains("audio-exclusive-mode", StringComparison.Ordinal) Then
                    完成源.TrySetException(New 播放器异常(-1, 读取事件消息(e.详情JSON)))
                End If
            End Sub
        AddHandler 目标.设备变化, 设备处理
        AddHandler 目标.错误, 错误处理
        Using 超时源 = CancellationTokenSource.CreateLinkedTokenSource(取消标记)
            超时源.CancelAfter(TimeSpan.FromSeconds(10))
            Using 取消注册 = 超时源.Token.Register(Sub() 完成源.TrySetCanceled(超时源.Token))
                Try
                    目标.设置WASAPI独占模式(独占)
                    Await 完成源.Task
                Catch ex As OperationCanceledException When Not 取消标记.IsCancellationRequested
                    Throw New TimeoutException("等待 WASAPI 模式切换超时。", ex)
                Finally
                    RemoveHandler 目标.设备变化, 设备处理
                    RemoveHandler 目标.错误, 错误处理
                End Try
            End Using
        End Using
    End Function

    Private Async Function 尝试恢复独占Async(目标 As 播放器会话) As Task
        If 已释放 OrElse 目标 Is Nothing OrElse Not ReferenceEquals(会话, 目标) Then Return
        Try
            Await 设置会话WASAPI模式Async(目标, True, CancellationToken.None)
        Catch
            ' 保留原媒体优先；设备拒绝恢复独占时由原生错误事件报告并留在共享。
        End Try
    End Function

    Private Function 创建会话(解码器 As 解码模式, 色彩模式 As 色彩输出模式,
                            性能 As 播放性能选项) As 播放器会话
        上次蓝牙补偿100纳秒 = Long.MinValue
        Dim 新会话 As New 播放器会话(New 播放器配置 With {
            .解码器 = 解码器,
            .渲染引擎 = 性能.渲染引擎,
            .色彩模式 = 色彩模式,
            .SDR峰值尼特 = 当前SDR峰值尼特,
            .HDR峰值尼特 = 取得HDR输出峰值参数(色彩模式),
            .SDR纸白尼特 = SDR纸白尼特,
            .强制HDR输出 = 强制HDR输出,
            .缩放质量 = 性能.缩放质量,
            .首选解码适配器索引 = 性能.GPU设备索引,
            .视频缓冲区策略 = 性能.视频缓冲区策略,
            .音频缓冲区策略 = 性能.音频缓冲区策略,
            .启用空间音频 = 性能.启用空间音频,
            .启用单声道音频 = 性能.启用单声道音频,
            .输出窗口句柄 = IntPtr.Zero,
            .事件同步上下文 = 事件同步上下文
        })
        Try
            新会话.设置音频响度(设置.实例对象)
            ' 打开前先把会话级视频增强偏好登记进去：内核在打开解码器时读取
            ' RequestedVideoSuperResolution/RequestedVideoAutoHdr，决定是否为
            ' D3D12VA 优先绑定渲染器适配器。若等 媒体已打开 再重放，解码器已经
            ' 按 Off 选完后端，VSR/HDR 会因拿到非 D3D12VA 纹理而无法接入 bridge。
            新会话.设置视频超分辨率(设置.实例对象.RTX视频超分辨率)
            新会话.设置视频自动HDR(设置.实例对象.NVIDIA自动HDR)
            Return 新会话
        Catch
            新会话.释放()
            Throw
        End Try
    End Function

    Friend Function 取得HDR输出峰值参数(色彩模式 As 色彩输出模式) As Single
        ' 这是托管/原生色彩管线的单位和所有权边界：该值描述 HDR 交换链的
        ' 目标显示峰值，不是 HDR 源峰值，更不能参与 HDR -> SDR 的 BT.2390 映射。
        If 色彩模式 = 色彩输出模式.峰值映射HDR Then Return 当前HDR输出峰值尼特
        Return 0.0F
    End Function

    Private Sub 开始自动加载外部音频(媒体路径 As String)
        取消外部音频加载()
        If 光盘路径.是光盘路径(媒体路径) OrElse Not 当前媒体是视频 Then Return

        Dim 本次取消 As New CancellationTokenSource()
        外部音频加载取消 = 本次取消
        Dim 忽略 = 自动加载同名外部音频Async(媒体路径, 本次取消)
    End Sub

    Private Async Function 自动加载同名外部音频Async(媒体路径 As String,
                                                本次取消 As CancellationTokenSource) As Task
        Try
            Dim 候选音频 = Await 外部音频自动加载器.扫描同名音频Async(媒体路径, 本次取消.Token)
            If 本次取消.IsCancellationRequested OrElse 已释放 OrElse
                Not ReferenceEquals(外部音频加载取消, 本次取消) OrElse
                Not String.Equals(当前文件路径, 媒体路径, StringComparison.OrdinalIgnoreCase) OrElse
                Not 当前媒体是视频 OrElse 候选音频.Count = 0 Then Return

            会话?.加载外部音轨(候选音频(0))
        Catch ex As OperationCanceledException
            ' 新媒体、手动选择或关闭操作已经取代本次自动加载。
        Catch
            ' 同名外挂音频是可选资源；加载失败不影响媒体播放。
        Finally
            If ReferenceEquals(外部音频加载取消, 本次取消) Then 外部音频加载取消 = Nothing
            本次取消.Dispose()
        End Try
    End Function

    Private Sub 取消外部音频加载()
        Dim 取消源 = Interlocked.Exchange(外部音频加载取消, Nothing)
        取消源?.Cancel()
    End Sub

    Private Sub 恢复流选择(目标 As 播放器会话, 信息 As 媒体信息, 视频流 As Integer, 音频流 As Integer)
        If 信息 Is Nothing Then Return
        If 视频流 >= 0 AndAlso 信息.流.Any(Function(x) x.索引 = 视频流 AndAlso x.类型 = "video" AndAlso Not x.是封面图) Then
            目标.选择视频流(视频流)
        End If
        If 音频流 >= 0 AndAlso 信息.流.Any(Function(x) x.索引 = 音频流 AndAlso x.类型 = "audio") Then
            目标.选择音频流(音频流)
        End If
    End Sub

    Private Sub 添加会话事件(目标 As 播放器会话)
        AddHandler 目标.状态变化, AddressOf 会话_状态变化
        AddHandler 目标.打开完成, AddressOf 会话_打开完成
        AddHandler 目标.首帧呈现, AddressOf 会话_首帧呈现
        AddHandler 目标.操作完成, AddressOf 会话_操作完成
        AddHandler 目标.播放结束, AddressOf 会话_播放结束
        AddHandler 目标.色彩模式变化, AddressOf 会话_色彩模式变化
        AddHandler 目标.设备变化, AddressOf 会话_设备变化
        AddHandler 目标.错误, AddressOf 会话_错误
    End Sub

    Private Sub 移除会话事件(目标 As 播放器会话)
        RemoveHandler 目标.状态变化, AddressOf 会话_状态变化
        RemoveHandler 目标.打开完成, AddressOf 会话_打开完成
        RemoveHandler 目标.首帧呈现, AddressOf 会话_首帧呈现
        RemoveHandler 目标.操作完成, AddressOf 会话_操作完成
        RemoveHandler 目标.播放结束, AddressOf 会话_播放结束
        RemoveHandler 目标.色彩模式变化, AddressOf 会话_色彩模式变化
        RemoveHandler 目标.设备变化, AddressOf 会话_设备变化
        RemoveHandler 目标.错误, AddressOf 会话_错误
    End Sub

    Private Sub 会话_状态变化(sender As Object, e As 播放器事件参数)
        If sender Is 会话 Then RaiseEvent 状态已变化(Me, EventArgs.Empty)
    End Sub

    Private Sub 会话_打开完成(sender As Object, e As 播放器事件参数)
        If sender IsNot 会话 Then Return
        应用蓝牙音频延迟()
        Try
            RaiseEvent 媒体已打开(Me,
                New 播放器媒体事件参数(当前文件路径, 会话.当前媒体信息, 会话.当前快照, False))
        Catch ex As 播放器异常
        End Try
    End Sub

    Private Sub 会话_首帧呈现(sender As Object, e As 首帧呈现事件参数)
        If sender IsNot 会话 Then Return
        RaiseEvent 首帧呈现(Me, e)
    End Sub

    Private Sub 会话_操作完成(sender As Object, e As 播放器事件参数)
        If sender IsNot 会话 Then Return
        尝试完成跳转(sender, e.详情JSON)
        Try
            Using 文档 = JsonDocument.Parse(e.详情JSON)
                Dim 操作 As JsonElement
                If 文档.RootElement.TryGetProperty("operation", 操作) AndAlso
                    操作.GetString() = "seek-unavailable" Then
                    RaiseEvent 操作提示(Me, New 播放器操作提示事件参数("目标位置尚未写入，继续播放现有数据"))
                End If
            End Using
        Catch ex As JsonException
        End Try
        RaiseEvent 状态已变化(Me, EventArgs.Empty)
    End Sub

    Private Sub 会话_播放结束(sender As Object, e As 播放器事件参数)
        If sender IsNot 会话 Then Return
        ' 先记成"已完成"，再通知列表前进：续播条不会再从片尾跳一次。
        保存当前播放进度(已完成:=True, 立即落盘:=True)
        RaiseEvent 播放结束(Me, EventArgs.Empty)
    End Sub

    Private Sub 会话_色彩模式变化(sender As Object, e As 播放器事件参数)
        If sender IsNot 会话 Then Return
        RaiseEvent 状态已变化(Me, EventArgs.Empty)
        Dim 快照 = 安全读取快照()
        If 是有效HDR源(快照) Then
            Dim 可以强制开启 = 用户请求过HDR AndAlso
                当前色彩输出 = 色彩输出模式.峰值映射HDR AndAlso
                快照.实际色彩模式 <> 色彩输出模式.峰值映射HDR AndAlso Not 强制HDR输出
            RaiseEvent HDR输出状态已确认(Me,
                New 播放器HDR状态事件参数(取得HDR模式说明(快照), 可以强制开启))
        End If
    End Sub

    Private Sub 会话_设备变化(sender As Object, e As 播放器事件参数)
        If sender IsNot 会话 Then Return
        Dim 快照 = 安全读取快照()
        If 快照 IsNot Nothing Then 当前解码器 = 快照.解码器
        Dim 解码回退 = False
        Dim 回退原因 As String = String.Empty
        Dim 独占回退 = False
        Dim 独占回退原因 As String = String.Empty
        Dim 音频不可用 = False
        Dim 音频不可用原因 As String = String.Empty
        ' IAMF 音频回退：内核在 libiamf 打不开时发 {"type":"audio","iamf":true,"fallback":true}。
        ' 必须先甄别再解析 fallback —— 否则会落进下面的 解码回退 分支，把音频回退
        ' 误报成 "GPU 解码已回退到 CPU"。
        Dim 音频IAMF回退 = False
        Dim 音频IAMF回退原因 As String = String.Empty
        ' 音频直通回退：内核在直通通道（模块打包/独占非 PCM 端点）半路放弃时发
        ' {"type":"audio","passthrough":true,"fallback":true,"reason":"..."}，与 IAMF 同构甄别。
        Dim 音频直通回退 = False
        Dim 音频直通回退原因 As String = String.Empty
        Try
            Using 文档 = JsonDocument.Parse(e.详情JSON)
                Dim 音频类型 As JsonElement
                Dim 是音频IAMF = 文档.RootElement.TryGetProperty("type", 音频类型) AndAlso
                    音频类型.ValueKind = JsonValueKind.String AndAlso
                    音频类型.GetString() = "audio" AndAlso
                    文档.RootElement.TryGetProperty("iamf", 音频类型) AndAlso
                    音频类型.ValueKind = JsonValueKind.True
                Dim 是音频直通 = 文档.RootElement.TryGetProperty("type", 音频类型) AndAlso
                    音频类型.ValueKind = JsonValueKind.String AndAlso
                    音频类型.GetString() = "audio" AndAlso
                    文档.RootElement.TryGetProperty("passthrough", 音频类型) AndAlso
                    音频类型.ValueKind = JsonValueKind.True
                Dim 独占 As JsonElement
                If 文档.RootElement.TryGetProperty("exclusive", 独占) Then
                    当前WASAPI模式 = If(独占.GetBoolean(), WASAPI共享模式.独占, WASAPI共享模式.共享)
                End If
                Dim 回退 As JsonElement
                If 文档.RootElement.TryGetProperty("fallback", 回退) Then
                    If 是音频IAMF Then
                        音频IAMF回退 = 回退.GetBoolean()
                    ElseIf 是音频直通 Then
                        音频直通回退 = 回退.GetBoolean()
                    Else
                        解码回退 = 回退.GetBoolean()
                    End If
                ElseIf 文档.RootElement.TryGetProperty("hardwareFallback", 回退) Then
                    解码回退 = 回退.GetBoolean()
                End If
                Dim 原因 As JsonElement
                If 解码回退 AndAlso 文档.RootElement.TryGetProperty("reason", 原因) AndAlso
                    原因.ValueKind = JsonValueKind.String Then 回退原因 = 原因.GetString()
                If 音频IAMF回退 AndAlso 文档.RootElement.TryGetProperty("reason", 原因) AndAlso
                    原因.ValueKind = JsonValueKind.String Then 音频IAMF回退原因 = 原因.GetString()
                If 音频直通回退 AndAlso 文档.RootElement.TryGetProperty("reason", 原因) AndAlso
                    原因.ValueKind = JsonValueKind.String Then 音频直通回退原因 = 原因.GetString()
                Dim 独占回退值 As JsonElement
                If 文档.RootElement.TryGetProperty("exclusiveFallback", 独占回退值) Then
                    独占回退 = 独占回退值.GetBoolean()
                End If
                If 独占回退 AndAlso 文档.RootElement.TryGetProperty("reason", 原因) AndAlso
                    原因.ValueKind = JsonValueKind.String Then 独占回退原因 = 原因.GetString()
                Dim 音频不可用值 As JsonElement
                If 文档.RootElement.TryGetProperty("audioUnavailable", 音频不可用值) Then
                    音频不可用 = 音频不可用值.GetBoolean()
                End If
                If 音频不可用 AndAlso 文档.RootElement.TryGetProperty("reason", 原因) AndAlso
                    原因.ValueKind = JsonValueKind.String Then 音频不可用原因 = 原因.GetString()
            End Using
        Catch
        End Try
        If 解码回退 Then
            ' 内核已经回退到 CPU，但用户偏好和当前会话的“请求配置”仍可能是 GPU。
            ' 实际解码器必须立刻反映 CPU；偏好保留用户当初的选择，下一次打开仍会
            ' 尝试 GPU。切换按钮按快照里的实际解码器翻转，不会再被偏好带偏。
            当前解码器 = 解码模式.CPU
            Dim 说明 = "GPU 解码已回退到 CPU"
            If Not String.IsNullOrWhiteSpace(回退原因) Then 说明 &= $"：{回退原因.Trim()}"
            RaiseEvent 操作提示(Me, New 播放器操作提示事件参数(说明))
        End If
        If 音频IAMF回退 Then
            Dim 说明 = "IAMF 空间音频已回退到常规解码，声场以容器声明为准。"
            If Not String.IsNullOrWhiteSpace(音频IAMF回退原因) Then 说明 &= $"：{音频IAMF回退原因.Trim()}"
            RaiseEvent 操作提示(Me, New 播放器操作提示事件参数(说明))
        End If
        If 音频直通回退 Then
            ' 直通回退话术（reason 枚举由内核给出）：模块拒绝/端点不支持/独占被占/
            ' 打包出错。模块缺席不发这条事件——那与"没有这个功能"同形。
            Dim 说明 = "音频源码直通未生效，已回退到常规解码，播放不中断。"
            If Not String.IsNullOrWhiteSpace(音频直通回退原因) Then 说明 &= $"：{音频直通回退原因.Trim()}"
            RaiseEvent 操作提示(Me, New 播放器操作提示事件参数(说明))
        End If
        If 独占回退 Then
            Dim 说明 = "音频设备当前无法使用独占模式，已切换到 WASAPI 共享模式继续播放。"
            If Not String.IsNullOrWhiteSpace(独占回退原因) Then 说明 &= $"{vbCrLf}{vbCrLf}{独占回退原因.Trim()}"
            RaiseEvent 操作提示(Me, New 播放器操作提示事件参数(
                说明, True, "WASAPI 独占模式不可用"))
        End If
        If 音频不可用 Then
            Dim 说明 = "音频设备正被其他应用独占。媒体已按 WASAPI 共享模式继续播放，但设备释放前暂时无声。"
            If Not String.IsNullOrWhiteSpace(音频不可用原因) Then 说明 &= $"{vbCrLf}{vbCrLf}{音频不可用原因.Trim()}"
            RaiseEvent 操作提示(Me, New 播放器操作提示事件参数(
                说明, True, "音频设备暂不可用"))
        End If
        RaiseEvent 状态已变化(Me, EventArgs.Empty)
    End Sub

    Private Sub 会话_错误(sender As Object, e As 播放器事件参数)
        If sender IsNot 会话 OrElse 已释放 Then Return
        If ReferenceEquals(sender, 跳转等待会话) Then 完成跳转(跳转等待, False)
        RaiseEvent 播放错误(Me, New 播放器错误事件参数(读取事件消息(e.详情JSON), "播放错误"))
        RaiseEvent 状态已变化(Me, EventArgs.Empty)
    End Sub

    Private Sub 应用音量()
        Try
            会话?.设置音量(当前音量, 已静音)
        Catch ex As 播放器异常
        End Try
    End Sub

    Private Sub 开始自动加载字幕(媒体路径 As String)
        If 已释放 OrElse String.IsNullOrWhiteSpace(媒体路径) OrElse 光盘路径.是光盘路径(媒体路径) OrElse
            Volatile.Read(当前字幕来源索引) <> 字幕来源关闭 Then Return
        Dim 本次取消 As New CancellationTokenSource()
        If Interlocked.CompareExchange(字幕加载取消, 本次取消, Nothing) IsNot Nothing Then
            本次取消.Dispose()
            Return
        End If
        Dim 忽略 = 自动加载同名字幕Async(媒体路径, 本次取消, 仅扫描:=AI字幕已启用)
    End Sub

    Private Function 字幕加载仍有效(媒体路径 As String, 本次取消 As CancellationTokenSource) As Boolean
        Return Not 本次取消.IsCancellationRequested AndAlso Not 已释放 AndAlso
            ReferenceEquals(Volatile.Read(字幕加载取消), 本次取消) AndAlso
            String.Equals(当前文件路径, 媒体路径, StringComparison.OrdinalIgnoreCase)
    End Function

    Private Async Function 自动加载同名字幕Async(媒体路径 As String, 本次取消 As CancellationTokenSource,
                                              仅扫描 As Boolean) As Task
        Dim 候选轨道 As 外部字幕轨道 = Nothing
        Try
            Dim 候选字幕 = Await 外部字幕自动加载器.扫描同名字幕Async(媒体路径, 本次取消.Token)
            If Not 字幕加载仍有效(媒体路径, 本次取消) Then Return
            发布外部字幕候选(候选字幕)
            If 仅扫描 OrElse AI字幕已启用 OrElse Not 字幕加载仍有效(媒体路径, 本次取消) Then Return
            Dim 内嵌字幕 = 安全读取媒体信息()?.流.
                Where(Function(x) x.类型 = "subtitle").
                OrderByDescending(Function(x) x.是默认流).FirstOrDefault()
            If 内嵌字幕 IsNot Nothing Then
                候选轨道 = Await Task.Run(
                    Function() 外部字幕自动加载器.加载内嵌字幕(媒体路径, 内嵌字幕, 本次取消.Token), 本次取消.Token)
                If AI字幕已启用 OrElse Not 字幕加载仍有效(媒体路径, 本次取消) Then Return
                发布内嵌字幕(候选轨道, 内嵌字幕.索引)
                候选轨道 = Nothing
                Return
            End If
            If 候选字幕.Count = 0 Then Return

            候选轨道 = Await 外部字幕自动加载器.尝试加载候选字幕Async(
                候选字幕, 媒体路径, 本次取消.Token)
            If AI字幕已启用 OrElse Not 字幕加载仍有效(媒体路径, 本次取消) Then Return
            If 候选轨道 Is Nothing Then Return

            Dim 参数 As New 播放器字幕事件参数(候选轨道.路径, 候选轨道.格式)
            注册容器字幕轨候选(候选轨道)
            发布外部字幕(候选轨道)
            候选轨道 = Nothing
            RaiseEvent 外部字幕已加载(Me, 参数)
        Catch ex As OperationCanceledException
            ' 新媒体、停止或关闭会取消尚未完成的自动加载。
        Catch ex As NotSupportedException
            If Not 已释放 AndAlso Not 本次取消.IsCancellationRequested AndAlso
                String.Equals(当前文件路径, 媒体路径, StringComparison.OrdinalIgnoreCase) Then
                RaiseEvent 播放错误(Me, New 播放器错误事件参数(ex.Message, "字幕不受支持"))
            End If
        Catch
            ' 外部字幕是可选资源，加载失败不影响媒体播放。
        Finally
            候选轨道?.释放()
            Interlocked.CompareExchange(字幕加载取消, Nothing, 本次取消)
            本次取消.Dispose()
        End Try
    End Function

    Private Sub 发布内嵌字幕(轨道 As 外部字幕轨道, 流索引 As Integer)
        Dim 待释放 = Interlocked.Exchange(当前内嵌字幕, 轨道)
        Interlocked.Exchange(当前字幕轨道, 轨道)
        Volatile.Write(当前字幕来源索引, 流索引)
        待释放?.释放()
        RaiseEvent 字幕选择已变化(Me, EventArgs.Empty)
        RaiseEvent 状态已变化(Me, EventArgs.Empty)
    End Sub

    Private Sub 发布外部字幕(轨道 As 外部字幕轨道)
        ArgumentNullException.ThrowIfNull(轨道)
        Dim 旧外部 = Interlocked.Exchange(已导入外部字幕, 轨道)
        Dim 旧内嵌 = Interlocked.Exchange(当前内嵌字幕, Nothing)
        Interlocked.Exchange(当前字幕轨道, 轨道)
        Volatile.Write(当前字幕来源索引, 字幕来源外部)
        旧内嵌?.释放()
        旧外部?.释放()
        RaiseEvent 字幕选择已变化(Me, EventArgs.Empty)
        RaiseEvent 状态已变化(Me, EventArgs.Empty)
    End Sub

    Private Sub 发布外部字幕候选(候选字幕 As IEnumerable(Of 外部字幕候选))
        ArgumentNullException.ThrowIfNull(候选字幕)
        Volatile.Write(外部字幕候选快照, 候选字幕.ToArray())
        RaiseEvent 字幕选择已变化(Me, EventArgs.Empty)
        RaiseEvent 状态已变化(Me, EventArgs.Empty)
    End Sub

    Private Sub 添加外部字幕候选(路径 As String, 格式 As 外部字幕格式,
                              Optional 字幕轨 As 媒体流信息 = Nothing)
        Dim 完整路径 = Path.GetFullPath(路径)
        Dim 当前候选 = Volatile.Read(外部字幕候选快照)
        ' 同一路径的多条容器轨都要保留（MKS 多轨切轨），去重按 (路径, 轨索引)。
        If 当前候选.Any(Function(x) String.Equals(x.路径, 完整路径, StringComparison.OrdinalIgnoreCase) AndAlso
                        x.轨索引 = If(字幕轨?.索引, -1)) Then Return
        Dim 新候选(当前候选.Length) As 外部字幕候选
        Array.Copy(当前候选, 新候选, 当前候选.Length)
        新候选(新候选.Length - 1) = New 外部字幕候选(完整路径, 格式, 字幕轨)
        Volatile.Write(外部字幕候选快照, 新候选)
    End Sub

    Private Sub 取消字幕加载()
        Dim 取消源 = Interlocked.Exchange(字幕加载取消, Nothing)
        取消源?.Cancel()
    End Sub

    Private Sub 释放当前字幕()
        取消字幕加载()
        Dim 当前 = Interlocked.Exchange(当前字幕轨道, Nothing)
        Dim 外部 = Interlocked.Exchange(已导入外部字幕, Nothing)
        Volatile.Write(外部字幕候选快照, Array.Empty(Of 外部字幕候选)())
        Dim 内嵌 = Interlocked.Exchange(当前内嵌字幕, Nothing)
        Volatile.Write(当前字幕来源索引, 字幕来源关闭)
        当前?.释放()
        外部?.释放()
        内嵌?.释放()
    End Sub

    Private Sub 开始自动加载弹幕(媒体路径 As String)
        If 光盘路径.是光盘路径(媒体路径) Then Return
        释放当前弹幕()
        Dim 本次取消 As New CancellationTokenSource()
        弹幕加载取消 = 本次取消
        Dim 忽略 = 自动加载同名弹幕Async(媒体路径, 本次取消)
    End Sub

    Private Async Function 自动加载同名弹幕Async(媒体路径 As String, 本次取消 As CancellationTokenSource) As Task
        Try
            Dim 候选资料库 = Await 弹幕自动加载器.尝试加载同名弹幕Async(媒体路径, 本次取消.Token)
            If 本次取消.IsCancellationRequested OrElse 已释放 OrElse
                Not ReferenceEquals(弹幕加载取消, 本次取消) OrElse
                Not String.Equals(当前文件路径, 媒体路径, StringComparison.OrdinalIgnoreCase) OrElse
                候选资料库 Is Nothing Then Return
            Interlocked.Exchange(当前弹幕资料库, 候选资料库)
            RaiseEvent 外部弹幕已加载(Me, New 播放器弹幕事件参数(
                Path.ChangeExtension(媒体路径, ".xml"), 候选资料库.数量))
        Catch ex As OperationCanceledException
            ' 新媒体、停止或关闭会取消尚未完成的自动加载。
        Catch
            ' 弹幕是可选资源，加载失败不影响媒体播放。
        Finally
            If ReferenceEquals(弹幕加载取消, 本次取消) Then 弹幕加载取消 = Nothing
            本次取消.Dispose()
        End Try
    End Function

    Private Sub 释放当前弹幕()
        Dim 取消源 = Interlocked.Exchange(弹幕加载取消, Nothing)
        取消源?.Cancel()
        Interlocked.Exchange(当前弹幕资料库, Nothing)
    End Sub

    Private Sub 开始自动加载歌词(媒体路径 As String)
        If 光盘路径.是光盘路径(媒体路径) Then Return
        释放当前歌词()
        If Not Volatile.Read(当前媒体是纯音频) Then Return
        Dim 本次取消 As New CancellationTokenSource()
        歌词加载取消 = 本次取消
        Dim 忽略 = 自动加载同名歌词Async(媒体路径, 本次取消)
    End Sub

    Private Async Function 自动加载同名歌词Async(媒体路径 As String,
                                            本次取消 As CancellationTokenSource) As Task
        Try
            ' ① 同名 .lrc 优先：它是显式的边车文件，用户放它就是想要它。
            Dim candidate = Await LRC歌词自动加载器.尝试加载同名歌词Async(媒体路径, 本次取消.Token)

            ' ② 没有边车就找**内嵌标签**。本地素材包验证过：歌词可能挂在
            '    容器级（mka/flac/mp3/m4a）或流级（opus），键名与大小写也不统一，
            '    还可能只有纯文本（无时间轴）。这些差异全部由 内嵌歌词提取器 吸收。
            If candidate Is Nothing Then
                candidate = Await 尝试加载内嵌歌词Async(本次取消.Token)
            End If

            If 本次取消.IsCancellationRequested OrElse 已释放 OrElse
                Not ReferenceEquals(歌词加载取消, 本次取消) OrElse
                Not String.Equals(当前文件路径, 媒体路径, StringComparison.OrdinalIgnoreCase) OrElse
                candidate Is Nothing Then Return
            Interlocked.Exchange(当前歌词资料, candidate)
            RaiseEvent 外部歌词已加载(Me, New 播放器歌词事件参数(candidate.路径, candidate.条目.Count))
        Catch ex As OperationCanceledException
        Catch ex As NotSupportedException
            If Not 已释放 AndAlso Not 本次取消.IsCancellationRequested Then
                RaiseEvent 操作提示(Me, New 播放器操作提示事件参数(
                    ex.Message, True, "不支持此歌词"))
            End If
        Catch
            ' 同名/内嵌歌词是可选资源；无法读取时不影响音频播放。
        Finally
            If ReferenceEquals(歌词加载取消, 本次取消) Then 歌词加载取消 = Nothing
            本次取消.Dispose()
        End Try
    End Function

    ''' <summary>从当前媒体信息里提取内嵌歌词。无可用标签时返回 Nothing。</summary>
    Private Function 尝试加载内嵌歌词Async(取消令牌 As CancellationToken) As Task(Of LRC歌词资料)
        Dim 信息 = 安全读取媒体信息()
        If 信息 Is Nothing Then Return Task.FromResult(Of LRC歌词资料)(Nothing)
        Dim 结果 = 内嵌歌词提取器.提取(信息)
        If 结果 Is Nothing Then Return Task.FromResult(Of LRC歌词资料)(Nothing)
        ' 纯文本载体（如 UNSYNCEDLYRICS）：有词但没有时间轴，**不能**当同步词用，
        ' 否则整首会挤在同一时刻。这里如实提示"有词但不能同步"，而不是把它当 0 条丢弃。
        If Not 结果.有条目 Then
            If Not String.IsNullOrWhiteSpace(结果.纯文本) Then
                RaiseEvent 操作提示(Me, New 播放器操作提示事件参数(
                    $"内嵌歌词「{结果.来源键}」没有时间轴，无法同步显示。", False, "歌词"))
            End If
            Return Task.FromResult(Of LRC歌词资料)(Nothing)
        End If
        Return Task.FromResult(结果.资料)
    End Function

    Private Sub 释放当前歌词()
        Dim 取消源 = Interlocked.Exchange(歌词加载取消, Nothing)
        取消源?.Cancel()
        Interlocked.Exchange(当前歌词资料, Nothing)
    End Sub

    Private Sub 释放当前会话(Optional 保留已加载字幕 As Boolean = False)
        取消跳转等待()
        取消外部音频加载()
        If Not 保留已加载字幕 Then
            释放当前字幕()
            释放当前弹幕()
            释放当前歌词()
        End If
        Dim 待释放 = 会话
        会话 = Nothing
        当前文件路径 = String.Empty
        Volatile.Write(当前媒体是纯音频, False)
        Volatile.Write(当前音乐包含封面, False)
        If 待释放 Is Nothing Then Return

        移除会话事件(待释放)
        Try
            待释放.停止()
        Catch ex As 播放器异常
        Finally
            待释放.释放()
        End Try
    End Sub

    Public Sub 释放() Implements IDisposable.Dispose
        If 已释放 Then Return
        已释放 = True
        Dim 取消源 = Interlocked.Exchange(会话操作取消, Nothing)
        取消源?.Cancel()
        释放当前会话()
        GC.SuppressFinalize(Me)
    End Sub

    Public Shared Function 可操作(状态 As 播放状态) As Boolean
        Return 状态 = 播放状态.就绪 OrElse 状态 = 播放状态.正在播放 OrElse
            状态 = 播放状态.已暂停 OrElse 状态 = 播放状态.播放结束
    End Function

    Private Shared Function 解码器说明(解码器 As 解码模式) As String
        Return If(解码器 = 解码模式.GPU, "GPU", "CPU")
    End Function

    ''' <summary>有效 HDR 源：标准 HDR 源，或外部模块已识别且内核无 HDR VUI 的 P5。</summary>
    Private Function 是有效HDR源(快照 As 播放器快照) As Boolean
        If 快照 Is Nothing Then Return False
        If 快照.是HDR源 Then Return True
        Return 播放器信息图层呈现器.视为HDR源(False, 读取色彩变换内容描述())
    End Function

    Friend Function 读取HDR操作提示() As String
        Dim 快照 = 安全读取快照()
        If Not 是有效HDR源(快照) Then Return String.Empty
        Return 取得HDR模式说明(快照)
    End Function

    Private Function 取得HDR模式说明(快照 As 播放器快照) As String
        ' 按**实际**档说话：说"看到的是什么"。只有在映射SDR 这一档才需要回看
        ' 请求值——请求真实HDR 却被内核降级，和用户主动选映射SDR 是两回事。
        ' 本函数服务有效 HDR 源（含外部模块 P5）；SDR 源由信息图层自己的色彩模式文本显示。
        If Not 是有效HDR源(快照) Then Return String.Empty
        Select Case 快照.实际色彩模式
            Case 色彩输出模式.映射到SDR
                If 快照.请求色彩模式 = 色彩输出模式.峰值映射HDR Then
                    Return "HDR 目标不可用，已映射到 SDR"
                End If
                Return "HDR 映射到 SDR"
            Case 色彩输出模式.原始HDR按SDR呈现
                Return "原始 HDR 按 SDR 呈现"
            Case 色彩输出模式.峰值映射HDR
                If 快照.是HDR源 Then Return $"{HDR规格文本(快照)} 真实高亮"
                Dim 档位 = 播放器信息图层呈现器.模块档位词(读取色彩变换内容描述())
                Return $"{If(档位.Length > 0, 档位, "HDR")} 真实高亮"
            Case Else
                Return String.Empty
        End Select
    End Function

    ''' <summary>操作提示用的 HDR 规格词（与信息图层 HDR 行同口径：HDR10 PQ / HDR HLG）。</summary>
    Private Shared Function HDR规格文本(快照 As 播放器快照) As String
        Select Case 快照.HDR规格
            Case HDR格式.HDR10Plus : Return "HDR10+"
            Case HDR格式.HLG : Return "HDR HLG"
            Case HDR格式.HDRVivid : Return "HDR Vivid"
            Case HDR格式.SMPTE2094App5 : Return "Eclipsa Video (2094-50)"
            Case Else : Return "HDR10 PQ"
        End Select
    End Function

    Private Shared Function 最小时间(左 As TimeSpan, 右 As TimeSpan) As TimeSpan
        Return If(左 <= 右, 左, 右)
    End Function

    Private Shared Async Function 恢复媒体位置Async(目标 As 播放器会话, 原光盘 As 光盘状态,
                                  恢复位置 As TimeSpan, 初始总时长 As TimeSpan,
                                  取消 As CancellationToken) As Task
        If 原光盘 IsNot Nothing AndAlso 原光盘.已打开 Then
            If 原光盘.菜单可见 Then
                If Not 目标.当前光盘状态.菜单可见 Then 目标.光盘导航(光盘命令.根菜单)
                Return
            End If
            If 原光盘.当前标题 > 0 Then
                目标.光盘导航(光盘命令.标题, 原光盘.当前标题)
                For i = 1 To 100
                    取消.ThrowIfCancellationRequested()
                    If 目标.当前光盘状态.当前标题 = 原光盘.当前标题 Then Exit For
                    Await Task.Delay(50, 取消)
                Next
                If 恢复位置 > TimeSpan.Zero Then
                    目标.跳转(恢复位置)
                    For i = 1 To 200
                        取消.ThrowIfCancellationRequested()
                        If 目标.当前快照.播放位置 + TimeSpan.FromSeconds(1) >= 恢复位置 Then Exit For
                        Await Task.Delay(50, 取消)
                    Next
                End If
                Return
            End If
        End If
        If 恢复位置 > TimeSpan.Zero Then
            ' File resume is applied by 打开Async after the new session is playing
            ' and the output window has been rebound; seeking here, before the
            ' first Play, could be discarded by the window rebind and leave a
            ' long seek stuck at its target on some 4K HDR sources.
        End If
    End Function

    Private Shared Function 读取事件消息(JSON As String) As String
        Try
            Using 文档 = JsonDocument.Parse(JSON)
                Dim 消息 As JsonElement
                If 文档.RootElement.TryGetProperty("message", 消息) Then
                    Dim 文本 = 消息.GetString()
                    If Not String.IsNullOrWhiteSpace(文本) Then Return 文本
                End If
            End Using
        Catch
        End Try
        Return "播放器发生未知错误。"
    End Function
End Class

Public NotInheritable Class 播放器媒体事件参数
    Inherits EventArgs

    Public Sub New(文件路径 As String, 媒体信息 As 媒体信息, 快照 As 播放器快照,
                   保留剪辑区间 As Boolean, Optional 恢复进度 As TimeSpan? = Nothing,
                   Optional 打开尺寸策略 As 视频打开尺寸策略? = Nothing)
        Me.文件路径 = 文件路径
        Me.媒体信息 = 媒体信息
        Me.快照 = 快照
        Me.保留剪辑区间 = 保留剪辑区间
        Me.恢复进度 = 恢复进度
        Me.打开尺寸策略 = 打开尺寸策略
    End Sub

    Public ReadOnly Property 文件路径 As String
    Public ReadOnly Property 媒体信息 As 媒体信息
    Public ReadOnly Property 快照 As 播放器快照
    Public ReadOnly Property 保留剪辑区间 As Boolean
    ''' <summary>非空表示这次打开确实从历史位置续播；供界面提示，不参与播放逻辑。</summary>
    Public ReadOnly Property 恢复进度 As TimeSpan?
    Public ReadOnly Property 打开尺寸策略 As 视频打开尺寸策略?
End Class

Public NotInheritable Class 播放器错误事件参数
    Inherits EventArgs

    Public Sub New(消息 As String, 标题 As String)
        Me.消息 = If(消息, "播放器发生未知错误。")
        Me.标题 = If(标题, "播放错误")
    End Sub

    Public ReadOnly Property 消息 As String
    Public ReadOnly Property 标题 As String
End Class

Public NotInheritable Class 播放器操作提示事件参数
    Inherits EventArgs

    Public Sub New(说明 As String, Optional 弹出提示 As Boolean = False,
                   Optional 标题 As String = "播放提示")
        Me.说明 = If(说明, String.Empty)
        Me.弹出提示 = 弹出提示
        Me.标题 = If(标题, "播放提示")
    End Sub

    Public ReadOnly Property 说明 As String
    Public ReadOnly Property 弹出提示 As Boolean
    Public ReadOnly Property 标题 As String
End Class

Public NotInheritable Class 播放器HDR状态事件参数
    Inherits EventArgs

    Public Sub New(说明 As String, Optional 可以强制开启 As Boolean = False)
        Me.说明 = 说明
        Me.可以强制开启 = 可以强制开启
    End Sub

    Public ReadOnly Property 说明 As String
    Public ReadOnly Property 可以强制开启 As Boolean
End Class

Public NotInheritable Class 播放器字幕事件参数
    Inherits EventArgs

    Public Sub New(路径 As String, 格式 As 外部字幕格式)
        Me.路径 = 路径
        Me.格式 = 格式
    End Sub

    Public ReadOnly Property 路径 As String
    Public ReadOnly Property 格式 As 外部字幕格式
End Class

Public NotInheritable Class 播放器歌词事件参数
    Inherits EventArgs

    Public Sub New(路径值 As String, 条目数值 As Integer)
        路径 = If(路径值, String.Empty)
        条目数 = Math.Max(0, 条目数值)
    End Sub

    Public ReadOnly Property 路径 As String
    Public ReadOnly Property 条目数 As Integer
End Class
