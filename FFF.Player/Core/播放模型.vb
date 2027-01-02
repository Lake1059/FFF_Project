Imports System.Text.Json
Imports System.Text.Json.Serialization

Public Enum 解码模式 As UInteger
    未指定 = 0
    CPU = 1
    GPU = 2
End Enum

Public Enum 色彩输出模式 As UInteger
    映射到SDR = 0
    原始HDR按SDR呈现 = 1
    峰值映射HDR = 2
End Enum

Public Enum 视频缩放模式 As UInteger
    着色器 = 0
    D3D11视频处理器 = 1
End Enum

Public Enum 视频缩放质量 As UInteger
    均衡 = 0
    高画质 = 1
End Enum

Public Enum HDR格式 As UInteger
    SDR = 0
    HDR10 = 1
    HDR10Plus = 2
    HLG = 3
    ' 保留的旧 ABI 槽位：内核不再产生此值。
    ReservedHdrFormat4 = 4
    HDRVivid = 5
    SMPTE2094App5 = 6
End Enum

Public Enum HDR处理路径 As UInteger
    无 = 0
    HDR10静态元数据 = 1
    HDR10Plus动态映射 = 2
    HLG显示器映射 = 3
    ' 保留的旧 ABI 槽位：内核不再产生此值。
    ReservedHdrPath4 = 4
    ReservedHdrPath5 = 5
    HDRVivid动态映射 = 6
    外部色彩变换 = 7
    SMPTE2094App5动态映射 = 8
End Enum

' 保留的旧 ABI 镜像：内核不再产生此值。
Public Enum 保留增强层类型 As UInteger
    无 = 0
    保留1 = 1
    保留2 = 2
    未知 = 3
End Enum

Public Enum 播放状态 As UInteger
    空闲 = 0
    正在打开 = 1
    就绪 = 2
    正在播放 = 3
    已暂停 = 4
    播放结束 = 5
    失败 = 6
    已关闭 = 7
End Enum

Public Enum WASAPI共享模式
    共享
    独占
End Enum

''' <summary>音频源码直通偏好（内核 FFF3FP_PT_MODE_*）：自动=条件满足即接管；
''' 强制=同自动但宿主把失败当显式提示；关=整体回退解码。</summary>
Public Enum 音频直通模式
    自动 = 0
    强制 = 1
    关 = 2
End Enum

''' <summary>双耳床渲染策略（内核 FFF3FP_SetAudioBinauralPolicy）。
''' 自动＝由端点形态决定（耳机/头戴式才双耳化）；强制＝用户压过形态判定。</summary>
Public Enum 双耳策略
    自动 = 0
    强制双耳 = 1
    强制立体声 = 2
End Enum

''' <summary>双耳状态快照（内核 FFF3FP_GetAudioBinauralStatus 的四个输出）。
''' 形态是内核渲染器真正打开的那个端点的 EndpointFormFactor 原值：
''' 1=扬声器 3=耳机 5=头戴式 9=数字输出（HDMI/USB DAC 都在这一档）。</summary>
Public Structure 双耳状态
    Public ReadOnly 策略 As 双耳策略
    Public ReadOnly 端点形态 As UInteger
    ''' <summary>策略与端点形态合起来是否该把床双耳化。</summary>
    Public ReadOnly 期望双耳 As Boolean
    ''' <summary>插槽已装且端点是 2 声道：控件能动作的前提，否则应当隐藏。</summary>
    Public ReadOnly 可用 As Boolean

    Public Sub New(策略 As 双耳策略, 端点形态 As UInteger, 期望双耳 As Boolean, 可用 As Boolean)
        Me.策略 = 策略
        Me.端点形态 = 端点形态
        Me.期望双耳 = 期望双耳
        Me.可用 = 可用
    End Sub

    Public Shared ReadOnly 不可用 As New 双耳状态(双耳策略.自动, 0UI, False, False)
End Structure

Public Enum 播放器事件类型 As UInteger
    状态变化 = 1
    打开完成 = 2
    操作完成 = 3
    播放结束 = 4
    错误 = 5
    色彩模式变化 = 6
    设备变化 = 7
    ''' <summary>首帧已呈现（原生每 Open 发一次）。detail JSON 带 presented/total/width/height。
    ''' 数值必须与 FFF.Native/3FP/Api/FFF.Player.Api.h 的 FFF3FPEvent::FirstFramePresented=8 一致。</summary>
    首帧呈现 = 8
End Enum

Public Enum 播放器渲染引擎 As UInteger
    Direct3D11 = 0
    Direct3D12 = 1
End Enum

Public NotInheritable Class 播放器配置
    Public Property 渲染引擎 As 播放器渲染引擎
    Public Property 解码器 As 解码模式
    Public Property 色彩模式 As 色彩输出模式 = 色彩输出模式.映射到SDR
    ' HDR→SDR 的目标参考白（BT.2408 的 203 nit 漫反射白），与设置项同一口径。
    Public Property SDR峰值尼特 As Single = 203.0F
    ' 0 = 自动使用显示器能力；正值由未来的用户峰值设置覆盖。
    Public Property HDR峰值尼特 As Single = 0.0F
    Public Property SDR纸白尼特 As Single = 203.0F
    Public Property 强制HDR输出 As Boolean
    Public Property 缩放质量 As 视频缩放质量 = 视频缩放质量.高画质
    Public Property 首选解码适配器索引 As Integer = -1
    Public Property 视频缓冲区策略 As Integer
    Public Property 音频缓冲区策略 As Integer
    Public Property 启用空间音频 As Boolean = True
    Public Property 启用单声道音频 As Boolean = False
    ''' <summary>音频直通偏好；只有模块在场且端点支持时才接管。</summary>
    Public Property 音频直通 As 音频直通模式 = 音频直通模式.自动
    ' SDR 源的 scRGB 呈现策略，对应内核 FFF3FPConfiguration.sdrScRgbMode。
    ' 1 = 自动（默认）：位深 >8 的 SDR 源优先上 16bit scRGB 链；
    ' 0 = 从不：留在 8/10bit gamma 链（历史行为，留作退回开关）。
    ' "优先"不是"必须"：显示器未被 Windows 报为高级色彩、系统/驱动没有 ACM 色彩空间 API、
    ' 或交换链拒绝 G10 时，内核自动退回 10bit（8bit 源退回 8bit），不需要这里参与。
    Public Property SDRscRGB模式 As UInteger = 1UI
    Public Property 输出窗口句柄 As IntPtr
    Public Property 音频端点标识 As String = String.Empty
    Public Property 事件同步上下文 As Threading.SynchronizationContext

    Friend Sub 验证()
        If 解码器 = 解码模式.未指定 Then Throw New ArgumentException("必须由调用方明确选择 CPU 或 GPU 解码。", NameOf(解码器))
        If 解码器 <> 解码模式.CPU AndAlso 解码器 <> 解码模式.GPU Then Throw New ArgumentOutOfRangeException(NameOf(解码器))
        If SDR峰值尼特 <= 0 OrElse Not Single.IsFinite(SDR峰值尼特) Then Throw New ArgumentOutOfRangeException(NameOf(SDR峰值尼特))
        If HDR峰值尼特 < 0 OrElse HDR峰值尼特 > 10000 OrElse Not Single.IsFinite(HDR峰值尼特) Then Throw New ArgumentOutOfRangeException(NameOf(HDR峰值尼特))
        If SDR纸白尼特 <= 0 OrElse Not Single.IsFinite(SDR纸白尼特) Then Throw New ArgumentOutOfRangeException(NameOf(SDR纸白尼特))
        If 缩放质量 <> 视频缩放质量.均衡 AndAlso 缩放质量 <> 视频缩放质量.高画质 Then Throw New ArgumentOutOfRangeException(NameOf(缩放质量))
        If 首选解码适配器索引 < -1 OrElse 首选解码适配器索引 > 15 Then Throw New ArgumentOutOfRangeException(NameOf(首选解码适配器索引))
        If 视频缓冲区策略 < 0 OrElse 视频缓冲区策略 > 2 Then Throw New ArgumentOutOfRangeException(NameOf(视频缓冲区策略))
        If 音频缓冲区策略 < 0 OrElse 音频缓冲区策略 > 2 Then Throw New ArgumentOutOfRangeException(NameOf(音频缓冲区策略))
        If 音频直通 < 音频直通模式.自动 OrElse 音频直通 > 音频直通模式.关 Then Throw New ArgumentOutOfRangeException(NameOf(音频直通))
    End Sub
End Class

Public Structure 视频输出原始像素
    Friend Sub New(值 As 原生视频像素探针)
        红 = 值.红
        绿 = 值.绿
        蓝 = 值.蓝
        Alpha = 值.Alpha
        缩放模式 = CType(值.视频缩放模式, 视频缩放模式)
        输出位深度 = CInt(值.输出位深度)
        色彩模式 = CType(值.色彩模式, 色彩输出模式)
    End Sub

    Public ReadOnly Property 红 As Single
    Public ReadOnly Property 绿 As Single
    Public ReadOnly Property 蓝 As Single
    Public ReadOnly Property Alpha As Single
    Public ReadOnly Property 缩放模式 As 视频缩放模式
    Public ReadOnly Property 输出位深度 As Integer
    Public ReadOnly Property 色彩模式 As 色彩输出模式
End Structure

Public NotInheritable Class 播放器快照
    Friend Sub New(值 As 原生播放器快照)
        状态 = CType(值.状态, 播放状态)
        解码器 = CType(值.解码器, 解码模式)
        请求色彩模式 = CType(值.请求色彩模式, 色彩输出模式)
        实际色彩模式 = CType(值.实际色彩模式, 色彩输出模式)
        播放位置 = TimeSpan.FromTicks(值.位置100纳秒)
        总时长 = TimeSpan.FromTicks(值.时长100纳秒)
        帧序号 = 值.帧序号
        原始帧PTS = 值.原始帧PTS
        帧时间基分子 = 值.帧时间基分子
        帧时间基分母 = 值.帧时间基分母
        当前视频流 = 值.当前视频流
        当前音频流 = 值.当前音频流
        视频宽度 = 值.视频宽度
        视频高度 = 值.视频高度
        是HDR源 = 值.是HDR源 <> 0
        正在使用外部音轨 = 值.正在使用外部音轨 <> 0
        外部音轨偏移 = TimeSpan.FromTicks(值.外部音轨偏移100纳秒)
        音频延迟 = TimeSpan.FromTicks(值.音频延迟100纳秒)
        已解码视频帧数 = 值.已解码视频帧数
        已呈现视频帧数 = 值.已呈现视频帧数
        已丢弃视频帧数 = 值.已丢弃视频帧数
        视频队列帧数 = CInt(值.视频队列帧数)
        解码跳帧档位 = CInt(值.解码跳帧档位)
        解码跳帧原因 = CInt(值.解码跳帧原因)
        动态HDR元数据应用版本 = CInt(值.动态HDR元数据应用版本)
        动态HDR元数据窗口数 = CInt(值.动态HDR元数据窗口数)
        动态HDR元数据目标尼特 = CInt(值.动态HDR元数据目标尼特)
        动态色调映射特性 = 值.动态色调映射特性
        动态窗口目标曲线峰值尼特 = CInt(Math.Min(值.动态窗口目标曲线峰值尼特, CUInt(Integer.MaxValue)))
        源峰值尼特 = 值.源峰值尼特
        已解码音频帧数 = 值.已解码音频帧数
        音频位置 = TimeSpan.FromTicks(值.音频位置100纳秒)
        音频缓冲时长 = TimeSpan.FromTicks(Math.Max(0, 值.音频缓冲100纳秒))
        音频欠载次数 = 值.音频欠载次数
        音频时间戳抖动帧数 = 值.音频时间戳抖动帧数
        音频不连续次数 = 值.音频不连续次数
        音频插入静音帧数 = 值.音频插入静音帧数
        音频丢弃重叠帧数 = 值.音频丢弃重叠帧数
        已合并视频帧数 = 值.已合并视频帧数
        音频拒绝帧数 = 值.音频拒绝帧数
        交换链呈现次数 = 值.交换链呈现次数
        呈现等待时长 = TimeSpan.FromTicks(CLng(Math.Min(值.呈现等待100纳秒, CULng(Long.MaxValue))))
        设备锁等待时长 = TimeSpan.FromTicks(CLng(Math.Min(值.设备锁等待100纳秒, CULng(Long.MaxValue))))
        硬件传输时长 = TimeSpan.FromTicks(CLng(Math.Min(值.硬件传输100纳秒, CULng(Long.MaxValue))))
        软件转换时长 = TimeSpan.FromTicks(CLng(Math.Min(值.软件转换100纳秒, CULng(Long.MaxValue))))
        视频实时比特率 = 值.视频实时比特率
        音频实时比特率 = 值.音频实时比特率
        视频输出位深度 = CInt(值.视频输出位深度)
        视频缩放 = CType(值.视频缩放模式, 视频缩放模式)
        时间轴代次 = 值.时间轴代次
        HDR规格 = CType(值.HDR格式, HDR格式)
        兼容HDR规格 = 值.兼容HDR格式
        HDR处理路径 = CType(值.HDR处理路径, HDR处理路径)
        ' 以下为旧 ABI 的保留槽位：内核不再分类，恒为 0 / False / 无。
        保留HDR配置档次 = CInt(值.保留HDR配置档次)
        保留HDR级别 = CInt(值.保留HDR级别)
        有保留HDR元数据 = 值.有保留HDR元数据 <> 0
        有保留增强层 = 值.有保留增强层 <> 0
        保留增强层类型 = CType(值.保留增强层类型, 保留增强层类型)
        动态HDR元数据有效 = 值.动态HDR元数据有效 <> 0
        HDR回退有效 = 值.HDR回退有效 <> 0
        显示器最小亮度 = 值.显示器最小亮度毫尼特 / 1000.0F
        显示器峰值尼特 = 值.显示器峰值尼特
        显示器全屏峰值尼特 = 值.显示器全屏峰值尼特
        HDR有效目标峰值尼特 = 值.HDR有效目标峰值尼特
        IAMF已接管 = 值.IAMF已接管 <> 0
        IAMF声道数 = CInt(值.IAMF声道数)
        IAMF声场系统 = CInt(值.IAMF声场系统)
        ' 接缝写入床归属：外部渲染器拥有为 1，矩阵折叠为 0。
        音频双耳渲染生效 = 值.音频双耳渲染 <> 0
        IAMF内容声道数 = CInt(值.IAMF内容声道数)
        ' 上传耗时是追加字段；与其它微秒级计时一样保留 100ns 精度。
        视频上传时长 = TimeSpan.FromTicks(CLng(Math.Min(值.视频上传100纳秒, CULng(Long.MaxValue))))
        ' 上传路径拆分计量。视频上传时长是整段上传步骤的总数，实测发现它是三种性质
        ' 不同的开销共用一个数，只有拆开才能判断上传到底贵在哪一步：
        '   上传映射等待 —— Map() 本身。D3D11 的 Map 不带 DO_NOT_WAIT 时会阻塞到 GPU
        '                    用完这块资源，等上一帧画完的代价落在这里。
        '   上传复制     —— 真正在搬的字节。
        '   降档重采样   —— 上传前降档策略在 CPU 侧做的 sws_scale，跑在上传之外。
        上传映射等待时长 = TimeSpan.FromTicks(CLng(Math.Min(值.上传映射等待100纳秒, CULng(Long.MaxValue))))
        上传复制时长 = TimeSpan.FromTicks(CLng(Math.Min(值.上传复制100纳秒, CULng(Long.MaxValue))))
        降档重采样时长 = TimeSpan.FromTicks(CLng(Math.Min(值.降档重采样100纳秒, CULng(Long.MaxValue))))
        缩放链趟数 = 值.缩放链趟数
        上传次数 = 值.上传次数
        上传复制字节 = 值.上传复制字节
        上传路径 = 值.上传路径
        播放速度 = 值.播放速度
        音频故障次数 = 值.音频故障次数
        ' 音频直通尾追加字段（2026-11-07）：生效路由 0=解码折叠 1=标准码流直通。
        音频直通已接管 = 值.音频直通已接管 <> 0
        音频直通路由 = 值.音频直通模式
        音频直通编解码 = 值.音频直通编解码
        传入数据包异常 = 值.传入数据包异常
        时间戳异常 = 值.时间戳异常
        读取过慢 = 值.读取过慢
        读取错误 = 值.读取错误
        解码错误 = 值.解码错误
        数据未写入 = 值.数据未写入
        已知总时长 = 值.已知总时长 <> 0
        等待文件写入 = 值.等待文件写入 <> 0
        已读取范围 = TimeSpan.FromTicks(Math.Max(0, 值.已读取范围100纳秒))
    End Sub

    Public ReadOnly Property 状态 As 播放状态
    Public ReadOnly Property 解码器 As 解码模式
    Public ReadOnly Property 请求色彩模式 As 色彩输出模式
    Public ReadOnly Property 实际色彩模式 As 色彩输出模式
    Public ReadOnly Property 播放位置 As TimeSpan
    Public ReadOnly Property 播放速度 As Double
    Public ReadOnly Property 音频故障次数 As ULong
    Public ReadOnly Property 已知总时长 As Boolean
    Public ReadOnly Property 等待文件写入 As Boolean
    Public ReadOnly Property 已读取范围 As TimeSpan
    Public ReadOnly Property 传入数据包异常 As ULong
    Public ReadOnly Property 时间戳异常 As ULong
    Public ReadOnly Property 读取过慢 As ULong
    Public ReadOnly Property 读取错误 As ULong
    Public ReadOnly Property 解码错误 As ULong
    Public ReadOnly Property 数据未写入 As ULong
    Public ReadOnly Property 总时长 As TimeSpan
    Public ReadOnly Property 帧序号 As Long
    Public ReadOnly Property 原始帧PTS As Long
    Public ReadOnly Property 帧时间基分子 As Integer
    Public ReadOnly Property 帧时间基分母 As Integer
    Public ReadOnly Property 当前视频流 As Integer
    Public ReadOnly Property 当前音频流 As Integer
    Public ReadOnly Property 视频宽度 As UInteger
    Public ReadOnly Property 视频高度 As UInteger
    Public ReadOnly Property 是HDR源 As Boolean
    Public ReadOnly Property 正在使用外部音轨 As Boolean
    Public ReadOnly Property 外部音轨偏移 As TimeSpan
    ''' <summary>内嵌音轨的音频延迟（唇音同步）：正值 = 声音落后于画面。
    ''' 会话级偏好；经 设置音频延迟 修改。</summary>
    Public ReadOnly Property 音频延迟 As TimeSpan
    Public ReadOnly Property 已解码视频帧数 As ULong
    Public ReadOnly Property 已呈现视频帧数 As ULong
    Public ReadOnly Property 已丢弃视频帧数 As ULong
    Public ReadOnly Property 视频队列帧数 As Integer
    ''' <summary>解码跳帧的生效档位：0=全解，1=仅丢非参考帧，2=仅解关键帧。</summary>
    Public ReadOnly Property 解码跳帧档位 As Integer
    ''' <summary>跳帧原因位：1=确认解码瓶颈，2=确认呈现瓶颈；0=未跳帧。</summary>
    Public ReadOnly Property 解码跳帧原因 As Integer
    ''' <summary>ST 2094-40 应用版本：0=早期版，1=现行 HDR10+；255=没有 HDR10+ 元数据。</summary>
    Public ReadOnly Property 动态HDR元数据应用版本 As Integer
    ''' <summary>当前帧 ST 2094-40 处理窗口数；0=没有动态元数据。</summary>
    Public ReadOnly Property 动态HDR元数据窗口数 As Integer
    ''' <summary>ST 2094-40 目标显示峰值（cd/m²）；0=未知。</summary>
    Public ReadOnly Property 动态HDR元数据目标尼特 As Integer
    ''' <summary>片内动态映射实际生效特性位（原生动态色调映射特性.*）；0=回退静态路径。</summary>
    Public ReadOnly Property 动态色调映射特性 As UInteger
    ''' <summary>窗口 0 曲线目标峰值（cd/m²），未应用曲线时为 0。</summary>
    Public ReadOnly Property 动态窗口目标曲线峰值尼特 As Integer
    Public ReadOnly Property 源峰值尼特 As UInteger
    Public ReadOnly Property 已解码音频帧数 As ULong
    ''' <summary>床由外部渲染器拥有；缺席或未解锁时为假。</summary>
    Public ReadOnly Property 音频双耳渲染生效 As Boolean
    Public ReadOnly Property 音频位置 As TimeSpan
    Public ReadOnly Property 音频缓冲时长 As TimeSpan
    Public ReadOnly Property 音频欠载次数 As ULong
    Public ReadOnly Property 音频时间戳抖动帧数 As ULong
    Public ReadOnly Property 音频不连续次数 As ULong
    Public ReadOnly Property 音频插入静音帧数 As ULong
    Public ReadOnly Property 音频丢弃重叠帧数 As ULong
    Public ReadOnly Property 已合并视频帧数 As ULong
    Public ReadOnly Property 音频拒绝帧数 As ULong
    Public ReadOnly Property 交换链呈现次数 As ULong
    Public ReadOnly Property 呈现等待时长 As TimeSpan
    Public ReadOnly Property 设备锁等待时长 As TimeSpan
    Public ReadOnly Property 硬件传输时长 As TimeSpan
    Public ReadOnly Property 软件转换时长 As TimeSpan
    Public ReadOnly Property 视频实时比特率 As ULong
    Public ReadOnly Property 音频实时比特率 As ULong
    Public ReadOnly Property 视频输出位深度 As Integer
    Public ReadOnly Property 视频缩放 As 视频缩放模式
    Public ReadOnly Property 时间轴代次 As ULong
    Public ReadOnly Property HDR规格 As HDR格式
    Public ReadOnly Property 兼容HDR规格 As UInteger
    Public ReadOnly Property HDR处理路径 As HDR处理路径
    ' 保留的旧 ABI 镜像：内核不再分类这些值。
    Public ReadOnly Property 保留HDR配置档次 As Integer
    Public ReadOnly Property 保留HDR级别 As Integer
    Public ReadOnly Property 有保留HDR元数据 As Boolean
    Public ReadOnly Property 有保留增强层 As Boolean
    Public ReadOnly Property 保留增强层类型 As 保留增强层类型
    Public ReadOnly Property 动态HDR元数据有效 As Boolean
    Public ReadOnly Property HDR回退有效 As Boolean
    Public ReadOnly Property 显示器最小亮度 As Single
    Public ReadOnly Property 显示器峰值尼特 As UInteger
    Public ReadOnly Property 显示器全屏峰值尼特 As UInteger
    Public ReadOnly Property HDR有效目标峰值尼特 As UInteger

    ' IAMF 沉浸式音频：由 AOM 参考解码器接管的音轨。
    ' IAMF声道数 是**渲染目标**（固定 7.1.4 = 12）；IAMF内容声道数 才是文件里
    ' 实际声明的声道数。两者不同时说明内容比渲染目标小 —— libiamf 会把多出的
    ' 声道填成数字静音（实测 7.1 留 4 路静音、7.1.2 留 2 路），所以不是假内容，
    ' 但报"7.1.4"会让用户以为四只音箱该响却没响。
    Public ReadOnly Property IAMF已接管 As Boolean
    Public ReadOnly Property IAMF声道数 As Integer
    Public ReadOnly Property IAMF声场系统 As Integer
    Public ReadOnly Property IAMF内容声道数 As Integer

    ' <summary>本帧把解码平面拷进着色器可见纹理所花的时间（追加字段）。</summary>
    Public ReadOnly Property 视频上传时长 As TimeSpan
    ''' <summary>上传步骤里 Map() 调用本身的耗时。D3D11 的 Map 不带 DO_NOT_WAIT 时会阻塞
    ''' 到 GPU 用完被映射的资源，所以等上一帧画完的代价出现在这里而不是呈现等待里。</summary>
    Public ReadOnly Property 上传映射等待时长 As TimeSpan
    ''' <summary>上传步骤里真正在搬字节的那一段（逐行 memcpy 或 UpdateSubresource）。</summary>
    Public ReadOnly Property 上传复制时长 As TimeSpan
    ''' <summary>上传前降档策略在 CPU 侧做的重采样耗时。它在视频上传时长之外，
    ''' 此前没有任何指标，这是那条策略能"数字上省钱、播放更慢"却不被发现的原因。</summary>
    Public ReadOnly Property 降档重采样时长 As TimeSpan
    ''' <summary>缩放链实际执行过的 pass 累计数。除以帧数得每帧趟数：缩放链是逐级减半构建的，
    ''' 所以极端降采样会在这里暴露成 GPU 代价，而不是藏在上传数字里。</summary>
    Public ReadOnly Property 缩放链趟数 As ULong

    ''' <summary>累计"上传了一张画面"的次数。除以呈现帧数才知道每呈现帧要搬几帧，
    ''' 因为被丢掉的帧同样可能已经上传过 —— 这是之前每一个带宽数字的分母来源。</summary>
    Public ReadOnly Property 上传次数 As ULong
    ''' <summary>累计真正交给拷贝例程的字节数。STAGING/DYNAMIC 两档按行精确统计，
    ''' UpdateSubresource 的打包与半浮点档由驱动掌握字节数，此处不记。</summary>
    Public ReadOnly Property 上传复制字节 As ULong
    ''' <summary>上一帧走的上传分支号（1 平面 STAGING、2 平面 DYNAMIC、3 打包、4 半浮点、5 RGB）。
    ''' 各档搬的字节数和内存类型不同，不区分就会把两档平均成一个没有意义的数。</summary>
    Public ReadOnly Property 上传路径 As UInteger

    ' <summary>内容的实际声场名（如 "7.1.4"）；非 IAMF 或未知系统返回空串。</summary>
    Public ReadOnly Property IAMF布局名 As String
        Get
            If Not IAMF已接管 Then Return String.Empty
            Return 原生IAMF声场系统.布局名(IAMF声场系统)
        End Get
    End Property

    ''' <summary>音频直通已接管当前音轨；模块缺席恒为假。</summary>
    Public ReadOnly Property 音频直通已接管 As Boolean
    ''' <summary>实际生效路由：0=解码折叠，1=IEC 码流直通（2 为 HT 端点预留）。</summary>
    Public ReadOnly Property 音频直通路由 As UInteger
    ''' <summary>接管轨的内核编解码枚举（FFF3FPAudioPassthroughCodec），未接管为 0。</summary>
    Public ReadOnly Property 音频直通编解码 As Integer

    ' <summary>状态栏/信息图层用的完整描述。
    ' 内容声道数与渲染目标一致时（7.1.4 素材）显示 "IAMF 7.1.4（12 声道）"；
    ' 内容更小时把两者都写出来，例如 "IAMF 7.1.4 渲染（内容 8 声道）" ——
    ' 既说明在按什么声场渲染，也说明文件里其实只有 8 路，避免用户以为
    ' 四只顶置音箱应当有声。</summary>
    Public ReadOnly Property IAMF描述 As String
        Get
            If Not IAMF已接管 Then Return String.Empty
            Dim 名 = IAMF布局名
            Dim 目标 = If(String.IsNullOrEmpty(名), $"{IAMF声道数} 声道", 名)
            ' 内容未上报（0）或与目标相同 => 只报一个数。
            If IAMF内容声道数 <= 0 OrElse IAMF内容声道数 = IAMF声道数 Then
                Return $"IAMF {目标}（{IAMF声道数} 声道）"
            End If
            Return $"IAMF {目标} 渲染（内容 {IAMF内容声道数} 声道）"
        End Get
    End Property
End Class

Public Enum 定时文字对齐
    靠前 = 0
    居中 = 1
    靠后 = 2
End Enum

<Flags>
Public Enum 定时文字样式
    无 = 0
    粗体 = 1
    斜体 = 2
    下划线 = 4
    删除线 = 8
    HDR高亮位图 = 16
    软阴影 = 32
End Enum

Public Structure 歌词呈现设置
    Public Sub New(模糊半径值 As Single, 模糊次数值 As Integer,
                   下采样倍率值 As Integer, 遮罩颜色ARGB值 As UInteger,
                   封面区域宽度百分比值 As Single, 歌词区域宽度百分比值 As Single,
                   封面左内边距百分比值 As Single, 封面右内边距百分比值 As Single,
                   封面垂直内边距百分比值 As Single)
        模糊半径 = 模糊半径值
        模糊次数 = 模糊次数值
        下采样倍率 = 下采样倍率值
        遮罩颜色ARGB = 遮罩颜色ARGB值
        封面区域宽度百分比 = 封面区域宽度百分比值
        歌词区域宽度百分比 = 歌词区域宽度百分比值
        封面左内边距百分比 = 封面左内边距百分比值
        封面右内边距百分比 = 封面右内边距百分比值
        封面垂直内边距百分比 = 封面垂直内边距百分比值
    End Sub

    Public Property 模糊半径 As Single
    Public Property 模糊次数 As Integer
    Public Property 下采样倍率 As Integer
    Public Property 遮罩颜色ARGB As UInteger
    Public Property 封面区域宽度百分比 As Single
    Public Property 歌词区域宽度百分比 As Single
    Public Property 封面左内边距百分比 As Single
    Public Property 封面右内边距百分比 As Single
    Public Property 封面垂直内边距百分比 As Single
End Structure

Public NotInheritable Class 定时文字命令
    Friend Sub New()
    End Sub

    Friend Property 是位图 As Boolean
    Friend Property 位图像素BGRA As Byte()
    Friend Property 位图宽度 As Integer
    Friend Property 位图高度 As Integer
    Friend Property 位图行跨度 As Integer

    Public Property 文本 As String = String.Empty
    Public Property 字体 As String = "Segoe UI"
    Public Property 字号 As Single
    Public Property 样式 As 定时文字样式
    Public Property 前景色ARGB As UInteger = &HFFFFFFFFUI
    Public Property 描边色ARGB As UInteger = &HFF000000UI
    Public Property 描边宽度 As Single
    Public Property 阴影色ARGB As UInteger
    Public Property 阴影X偏移 As Single
    Public Property 阴影Y偏移 As Single
    Public Property X As Single
    Public Property Y As Single
    Public Property 宽度 As Single
    Public Property 高度 As Single
    Public Property 水平对齐 As 定时文字对齐
    Public Property 垂直对齐 As 定时文字对齐
    Public Property 内容标识 As ULong

    Public Shared Function 创建文字(文本 As String, 字体 As String, 字号 As Single,
                                  区域 As RectangleF, 前景色ARGB As UInteger,
                                  描边色ARGB As UInteger, 描边宽度 As Single,
                                  水平对齐 As 定时文字对齐, 垂直对齐 As 定时文字对齐,
                                  Optional 样式 As 定时文字样式 = 定时文字样式.无,
                                  Optional 内容标识 As ULong = 0,
                                  Optional 阴影色ARGB As UInteger = 0,
                                  Optional 阴影X偏移 As Single = 0,
                                  Optional 阴影Y偏移 As Single = 0) As 定时文字命令
        Dim result As New 定时文字命令()
        result.设置文字(文本, 字体, 字号, 区域, 前景色ARGB, 描边色ARGB, 描边宽度,
                    水平对齐, 垂直对齐, 样式, 内容标识,
                    阴影色ARGB, 阴影X偏移, 阴影Y偏移)
        Return result
    End Function

    Friend Sub 设置文字(文本值 As String, 字体值 As String, 字号值 As Single,
                      区域 As RectangleF, 前景色值 As UInteger, 描边色值 As UInteger,
                      描边宽度值 As Single, 水平对齐值 As 定时文字对齐,
                      垂直对齐值 As 定时文字对齐, 样式值 As 定时文字样式,
                      Optional 内容标识值 As ULong = 0,
                      Optional 阴影色值 As UInteger = 0,
                      Optional 阴影X值 As Single = 0,
                      Optional 阴影Y值 As Single = 0)
        是位图 = False
        位图像素BGRA = Nothing
        位图宽度 = 0 : 位图高度 = 0 : 位图行跨度 = 0
        文本 = If(文本值, String.Empty)
        字体 = If(字体值, "Segoe UI")
        字号 = 字号值
        X = 区域.X : Y = 区域.Y : 宽度 = 区域.Width : 高度 = 区域.Height
        前景色ARGB = 前景色值 : 描边色ARGB = 描边色值 : 描边宽度 = 描边宽度值
        阴影色ARGB = 阴影色值 : 阴影X偏移 = 阴影X值 : 阴影Y偏移 = 阴影Y值
        水平对齐 = 水平对齐值 : 垂直对齐 = 垂直对齐值 : 样式 = 样式值
        内容标识 = If(内容标识值 <> 0, 内容标识值, 计算文字内容标识(文本, 字体))
    End Sub

    Private Shared Function 计算文字内容标识(文本 As String, 字体 As String) As ULong
        ' 内容标识只描述不可变的文字负载；位置、大小和样式由原生布局键另行混合。
        ' 因而滚动弹幕逐帧只改变 X/Y 时，可以安全复用 DirectWrite 布局。
        Dim hash As ULong = &HCBF29CE484222325UL
        混合文字内容(hash, 文本)
        混合文字内容(hash, 字体)
        Return If(hash = 0, 1UL, hash)
    End Function

    Private Shared Sub 混合文字内容(ByRef hash As ULong, value As String)
        For Each character In value
            hash = Numerics.BitOperations.RotateLeft(hash, 7) Xor CULng(AscW(character) And &HFFFF&)
        Next
        hash = Numerics.BitOperations.RotateLeft(hash, 7) Xor &HFFFFUL
    End Sub

    Public Shared Function 创建位图(像素BGRA As Byte(), 位图宽度 As Integer, 位图高度 As Integer,
                                   行跨度 As Integer, 区域 As RectangleF,
                                   Optional 内容标识 As ULong = 0,
                                   Optional HDR高亮 As Boolean = False) As 定时文字命令
        ArgumentNullException.ThrowIfNull(像素BGRA)
        Dim result As New 定时文字命令()
        result.设置位图(像素BGRA, 位图宽度, 位图高度, 行跨度, 区域, 内容标识, HDR高亮)
        Return result
    End Function

    Friend Sub 设置位图(像素BGRA As Byte(), 位图宽度值 As Integer, 位图高度值 As Integer,
                       行跨度值 As Integer, 区域 As RectangleF, 内容标识值 As ULong,
                       Optional HDR高亮值 As Boolean = False)
        ArgumentNullException.ThrowIfNull(像素BGRA)
        是位图 = True : 位图像素BGRA = 像素BGRA
        位图宽度 = 位图宽度值 : 位图高度 = 位图高度值 : 位图行跨度 = 行跨度值
        X = 区域.X : Y = 区域.Y : 宽度 = 区域.Width : 高度 = 区域.Height
        ' 池对象可能上一帧是文字命令；清掉所有引用和值，避免旧字幕负载
        ' 被位图命令无谓保活，也避免以后新增原生字段时读到陈旧状态。
        文本 = String.Empty : 字体 = String.Empty : 字号 = 0
        前景色ARGB = 0 : 描边色ARGB = 0 : 描边宽度 = 0
        阴影色ARGB = 0 : 阴影X偏移 = 0 : 阴影Y偏移 = 0
        水平对齐 = 定时文字对齐.靠前 : 垂直对齐 = 定时文字对齐.靠前
        样式 = If(HDR高亮值, 定时文字样式.HDR高亮位图, 定时文字样式.无)
        内容标识 = 内容标识值
    End Sub
End Class

Public NotInheritable Class 定时文字状态
    Friend Sub New(值 As 原生定时文字状态)
        已提交序号 = 值.已提交序号
        已绘制序号 = 值.已绘制序号
        命令数 = CInt(值.命令数)
        画布大小 = New Size(CInt(值.画布宽度), CInt(值.画布高度))
        图层呈现帧数 = 值.图层呈现帧数
        可见像素数 = 值.可见像素数
        精灵缓存命中次数 = 值.精灵缓存命中次数
        精灵缓存未命中次数 = 值.精灵缓存未命中次数
        后备缓冲获取次数 = 值.后备缓冲获取次数
        合成像素着色器调用次数 = 值.合成像素着色器调用次数
    End Sub
    Public ReadOnly Property 已提交序号 As ULong
    Public ReadOnly Property 已绘制序号 As ULong
    Public ReadOnly Property 命令数 As Integer
    Public ReadOnly Property 画布大小 As Size
    Public ReadOnly Property 图层呈现帧数 As UInteger
    Public ReadOnly Property 可见像素数 As ULong
    Public ReadOnly Property 精灵缓存命中次数 As ULong
    Public ReadOnly Property 精灵缓存未命中次数 As ULong
    Public ReadOnly Property 后备缓冲获取次数 As ULong
    Public ReadOnly Property 合成像素着色器调用次数 As ULong
End Class

Public NotInheritable Class 播放器弹幕事件参数
    Inherits EventArgs

    Friend Sub New(路径值 As String, 数量值 As Integer)
        路径 = 路径值
        数量 = 数量值
    End Sub

    Public ReadOnly Property 路径 As String
    Public ReadOnly Property 数量 As Integer
End Class

Public NotInheritable Class 媒体信息
    <JsonPropertyName("format")>
    Public Property 格式 As String = String.Empty
    <JsonPropertyName("formatLongName")>
    Public Property 格式全名 As String = String.Empty
    <JsonPropertyName("formatCodecId")>
    Public Property 格式编码ID As String = String.Empty
    <JsonPropertyName("compatibleBrands")>
    Public Property 兼容品牌 As String = String.Empty
    <JsonPropertyName("duration100ns")>
    Public Property 时长100纳秒 As Long
    <JsonPropertyName("startTime100ns")>
    Public Property 开始时间100纳秒 As Long
    <JsonPropertyName("bitRate")>
    Public Property 比特率 As Long
    <JsonPropertyName("fileSize")>
    Public Property 文件大小 As Long
    <JsonPropertyName("probeScore")>
    Public Property 探测可信度 As Integer
    <JsonPropertyName("staticImage")>
    Public Property 是静态图片 As Boolean
    ' 内核对当前流 hw_config 表的理论判定。默认 True：JSON 缺字段（旧内核）时
    ' 不锁定，宁可不拦、不误拦。
    <JsonPropertyName("hardwareDecodable")>
    Public Property 是硬件可解码 As Boolean = True
    <JsonPropertyName("metadata")>
    Public Property 元数据 As Dictionary(Of String, String) = New Dictionary(Of String, String)(StringComparer.OrdinalIgnoreCase)
    <JsonPropertyName("chapters")>
    Public Property 章节 As List(Of 媒体章节信息) = New List(Of 媒体章节信息)()
    <JsonPropertyName("streams")>
    Public Property 流 As List(Of 媒体流信息) = New List(Of 媒体流信息)()
    ' 静态图片的 GainMap 探针结果。旧内核不发此对象时为 Nothing；
    ' 即使发了，也只有 可用（applyOk && baseAvailable）才允许宿主显示切换按钮。
    <JsonPropertyName("gainmap")>
    Public Property GainMap As 媒体GainMap信息
    <JsonIgnore>
    Public ReadOnly Property 时长 As TimeSpan
        Get
            Return TimeSpan.FromTicks(时长100纳秒)
        End Get
    End Property
End Class

''' <summary>RebuildMediaInfo 的 gainmap 子对象（契约 §1.4）。键名与内核 JSON 逐一对齐，
''' 缺键时按默认值落（bool=False / double=0），宿主不得把"识别到"当成"已施加"。</summary>
Public NotInheritable Class 媒体GainMap信息
    <JsonPropertyName("present")>
    Public Property 有增益图 As Boolean
    <JsonPropertyName("form")>
    Public Property 形态 As String = String.Empty
    <JsonPropertyName("verdict")>
    Public Property 判定 As String = String.Empty
    <JsonPropertyName("reason")>
    Public Property 原因 As String = String.Empty
    <JsonPropertyName("applyOk")>
    Public Property 已施加成功 As Boolean
    <JsonPropertyName("baseAvailable")>
    Public Property 底图可用 As Boolean
    <JsonPropertyName("outW")>
    Public Property 输出宽 As Integer
    <JsonPropertyName("outH")>
    Public Property 输出高 As Integer
    <JsonPropertyName("headroomLinear")>
    Public Property 线性Headroom As Double
    <JsonPropertyName("baseHdrHeadroomLog2")>
    Public Property 基线HDRHeadroomLog2 As Double
    <JsonPropertyName("altHdrHeadroomLog2")>
    Public Property 替代HDRHeadroomLog2 As Double
    <JsonPropertyName("targetHeadroomLog2")>
    Public Property 目标HeadroomLog2 As Double
    <JsonPropertyName("applyWeight")>
    Public Property 施加权重 As Double
    ' 原生实际开关（无 Getter 导出，借 RebuildMediaInfo 的 gainmap JSON 上报）。
    ' 用可空：老内核不发此键时为 Nothing，宿主据此回退到"setter 成功 + 镜像"，
    ' 绝不能把"键缺失"误读成 False；也绝不参与 可用/可见性判定。
    <JsonPropertyName("enabled")>
    Public Property 启用 As Boolean?

    ''' <summary>能否在 GainMap 与原始底图之间来回切：真施加成功且保留了可回退的原始底图。</summary>
    <JsonIgnore>
    Public ReadOnly Property 可用 As Boolean
        Get
            Return 已施加成功 AndAlso 底图可用
        End Get
    End Property
End Class

Public NotInheritable Class 媒体章节信息
    <JsonPropertyName("startTime100ns")>
    Public Property 开始时间100纳秒 As Long
    <JsonPropertyName("title")>
    Public Property 标题 As String = String.Empty
End Class

Public NotInheritable Class 媒体流信息
    <JsonPropertyName("index")>
    Public Property 索引 As Integer
    <JsonPropertyName("streamId")>
    Public Property 流ID As Integer
    <JsonPropertyName("type")>
    Public Property 类型 As String = String.Empty
    <JsonPropertyName("codec")>
    Public Property 编码 As String = String.Empty
    <JsonPropertyName("codecLongName")>
    Public Property 编码全名 As String = String.Empty
    <JsonPropertyName("codecTag")>
    Public Property 编码标签 As String = String.Empty
    <JsonPropertyName("timeBaseNumerator")>
    Public Property 时间基分子 As Integer
    <JsonPropertyName("timeBaseDenominator")>
    Public Property 时间基分母 As Integer
    <JsonPropertyName("bitRate")>
    Public Property 比特率 As Long
    <JsonPropertyName("streamSize")>
    Public Property 流大小 As Long
    <JsonPropertyName("lossless")>
    Public Property 无损 As Boolean
    <JsonPropertyName("startTime100ns")>
    Public Property 开始时间100纳秒 As Long
    <JsonPropertyName("duration100ns")>
    Public Property 时长100纳秒 As Long
    <JsonPropertyName("frames")>
    Public Property 帧数 As Long
    <JsonPropertyName("extradataSize")>
    Public Property 编码附加数据字节数 As Integer
    <JsonPropertyName("default")>
    Public Property 是默认流 As Boolean
    <JsonPropertyName("forced")>
    Public Property 是强制流 As Boolean
    <JsonPropertyName("disposition")>
    Public Property 特性 As String = String.Empty
    <JsonPropertyName("metadata")>
    Public Property 元数据 As Dictionary(Of String, String) = New Dictionary(Of String, String)(StringComparer.OrdinalIgnoreCase)
    <JsonPropertyName("profile")>
    Public Property 配置档次 As String = String.Empty
    <JsonPropertyName("width")>
    Public Property 宽度 As Integer
    <JsonPropertyName("height")>
    Public Property 高度 As Integer
    <JsonPropertyName("averageFrameRateNumerator")>
    Public Property 平均帧率分子 As Integer
    <JsonPropertyName("averageFrameRateDenominator")>
    Public Property 平均帧率分母 As Integer
    <JsonPropertyName("nominalFrameRateNumerator")>
    Public Property 标称帧率分子 As Integer
    <JsonPropertyName("nominalFrameRateDenominator")>
    Public Property 标称帧率分母 As Integer
    <JsonPropertyName("frameRateMode")>
    Public Property 帧率模式 As String = String.Empty
    <JsonPropertyName("sampleAspectNumerator")>
    Public Property 采样宽高比分子 As Integer
    <JsonPropertyName("sampleAspectDenominator")>
    Public Property 采样宽高比分母 As Integer
    <JsonPropertyName("displayAspectNumerator")>
    Public Property 显示宽高比分子 As Integer
    <JsonPropertyName("displayAspectDenominator")>
    Public Property 显示宽高比分母 As Integer
    <JsonIgnore>
    Public ReadOnly Property 平均帧率 As Double
        Get
            Return If(平均帧率分母 > 0, CDbl(平均帧率分子) / 平均帧率分母, 0.0R)
        End Get
    End Property
    <JsonIgnore>
    Public ReadOnly Property 标称帧率 As Double
        Get
            Return If(标称帧率分母 > 0, CDbl(标称帧率分子) / 标称帧率分母, 0.0R)
        End Get
    End Property
    <JsonPropertyName("hdr")>
    Public Property 是HDR As Boolean
    <JsonPropertyName("attachedPicture")>
    Public Property 是封面图 As Boolean
    <JsonPropertyName("projection")>
    Public Property 投影 As String = String.Empty
    <JsonPropertyName("pixelFormat")>
    Public Property 像素格式 As String = String.Empty
    <JsonPropertyName("colorModel")>
    Public Property 色彩模型 As String = String.Empty
    <JsonPropertyName("chromaSubsampling")>
    Public Property 色度抽样 As String = String.Empty
    <JsonPropertyName("bitDepth")>
    Public Property 位深度 As Integer
    <JsonPropertyName("decoderPixelFormat")>
    Public Property 解码输出像素格式 As String = String.Empty
    <JsonPropertyName("decoderSurfaceFormat")>
    Public Property 解码表面像素格式 As String = String.Empty
    <JsonPropertyName("decoderBitDepth")>
    Public Property 解码输出位深度 As Integer
    <JsonPropertyName("hardwareAcceleration")>
    Public Property 硬件加速 As String = String.Empty
    <JsonPropertyName("enhancementDecoderPixelFormat")>
    Public Property 增强层解码像素格式 As String = String.Empty
    <JsonPropertyName("enhancementHardwareAcceleration")>
    Public Property 增强层硬件加速 As String = String.Empty
    <JsonPropertyName("colorRange")>
    Public Property 色彩范围 As Integer
    <JsonPropertyName("colorSpace")>
    Public Property 色彩空间 As Integer
    <JsonPropertyName("colorPrimaries")>
    Public Property 色彩原色 As Integer
    <JsonPropertyName("colorTransfer")>
    Public Property 色彩传递 As Integer
    ' 内核实际用于转换的色彩基础（元数据 + 码流/帧识别 + 推断），声明值缺席时
    ' 信息图层与媒体信息窗体据此显示，而不是整项消失。默认 -1：旧内核没有这些
    ' 字段，不能把 0（色彩矩阵里的 RGB）误当成有效值。
    <JsonPropertyName("colorPrimariesApplied")>
    Public Property 色彩原色应用 As Integer = -1
    <JsonPropertyName("colorTransferApplied")>
    Public Property 色彩传递应用 As Integer = -1
    <JsonPropertyName("colorSpaceApplied")>
    Public Property 色彩空间应用 As Integer = -1
    <JsonPropertyName("colorRangeApplied")>
    Public Property 色彩范围应用 As Integer = -1
    ' 每个应用值的证据来源：frame / bitstream / container / inferred。
    <JsonPropertyName("colorPrimariesAppliedSource")>
    Public Property 色彩原色应用来源 As String = String.Empty
    <JsonPropertyName("colorTransferAppliedSource")>
    Public Property 色彩传递应用来源 As String = String.Empty
    <JsonPropertyName("colorSpaceAppliedSource")>
    Public Property 色彩空间应用来源 As String = String.Empty
    <JsonPropertyName("colorRangeAppliedSource")>
    Public Property 色彩范围应用来源 As String = String.Empty
    <JsonPropertyName("chromaLocation")>
    Public Property 色度位置 As Integer
    <JsonPropertyName("fieldOrder")>
    Public Property 场序 As Integer
    <JsonPropertyName("level")>
    Public Property 编码级别 As Integer
    <JsonPropertyName("hdrFormat")>
    Public Property HDR格式 As String = String.Empty
    <JsonPropertyName("hdrCompatibility")>
    Public Property HDR兼容规格 As String = String.Empty
    <JsonPropertyName("hdrProcessingPath")>
    Public Property HDR处理说明 As String = String.Empty
    ' 保留的旧 ABI 镜像：恒为 0；字段保留，避免 JSON 布局漂移。
    <JsonPropertyName("reservedHdrProfile")>
    Public Property 保留HDR配置档次 As Integer
    <JsonPropertyName("reservedHdrLevel")>
    Public Property 保留HDR级别 As Integer
    <JsonPropertyName("reservedHdrMetadata")>
    Public Property 有保留HDR元数据 As Boolean
    <JsonPropertyName("reservedEnhancementLayer")>
    Public Property 保留增强层 As String = String.Empty
    <JsonPropertyName("hdrFallback")>
    Public Property HDR回退 As Boolean
    <JsonPropertyName("dynamicHdrMetadata")>
    Public Property 动态HDR元数据 As Boolean
    ' ST 2094-40 application_version（0/1）；旧内核或非 HDR10+ 流没有此键，默认 -1。
    <JsonPropertyName("hdr10PlusApplicationVersion")>
    Public Property HDR10Plus应用版本 As Integer = -1
    <JsonPropertyName("externalColorExtensionAvailable")>
    Public Property 外部色彩变换可用 As Boolean
    <JsonPropertyName("externalColorExtensionActive")>
    Public Property 外部色彩变换已启用 As Boolean
    <JsonPropertyName("masteringPrimaries")>
    Public Property 制片显示器色彩原色 As String = String.Empty
    <JsonPropertyName("masteringMinLuminance")>
    Public Property 制片显示器最小亮度 As Double
    <JsonPropertyName("masteringMaxLuminance")>
    Public Property 制片显示器最大亮度 As Double
    <JsonPropertyName("maxCLL")>
    Public Property 最大内容亮度 As Integer
    <JsonPropertyName("maxFALL")>
    Public Property 最大帧平均亮度 As Integer
    <JsonPropertyName("codecConfigurationBox")>
    Public Property 编码配置盒 As String = String.Empty
    <JsonPropertyName("sampleRate")>
    Public Property 采样率 As Integer
    <JsonPropertyName("channels")>
    Public Property 声道数 As Integer
    <JsonPropertyName("channelLayout")>
    Public Property 声道布局 As String = String.Empty
    <JsonPropertyName("sampleFormat")>
    Public Property 采样格式 As String = String.Empty
    <JsonPropertyName("bitsPerCodedSample")>
    Public Property 编码采样位数 As Integer
    <JsonPropertyName("rawSampleBits")>
    Public Property 原始采样位数 As Integer
    <JsonPropertyName("compressionMode")>
    Public Property 压缩模式 As String = String.Empty
    <JsonPropertyName("md5")>
    Public Property 未压缩内容MD5 As String = String.Empty
    <JsonPropertyName("frameSize")>
    Public Property 每帧采样数 As Integer
    <JsonPropertyName("initialPadding")>
    Public Property 起始填充采样数 As Integer
    <JsonPropertyName("trailingPadding")>
    Public Property 末尾填充采样数 As Integer
    <JsonPropertyName("seekPreroll")>
    Public Property 跳转预卷采样数 As Integer
    <JsonPropertyName("outputSampleRate")>
    Public Property 输出采样率 As Integer
    <JsonPropertyName("outputChannels")>
    Public Property 输出声道数 As Integer
    <JsonPropertyName("outputBitsPerSample")>
    Public Property 输出采样位数 As Integer
    <JsonPropertyName("outputValidBitsPerSample")>
    Public Property 输出有效采样位数 As Integer
    <JsonPropertyName("outputFloat")>
    Public Property 输出浮点 As Boolean
    <JsonPropertyName("language")>
    Public Property 语言 As String = String.Empty
    <JsonPropertyName("title")>
    Public Property 标题 As String = String.Empty
    ' 媒体信息窗体刷新签名用：声明值与应用值/来源任一变化都必须触发重建，否则
    ' 首帧后从 VUI/帧补出的色彩基础不会出现在窗体上（与 D3 同一失效形状）。
    <JsonIgnore>
    Public ReadOnly Property 色彩签名 As String
        Get
            Return $"{色彩原色}/{色彩传递}/{色彩空间}/{色彩范围}/" &
                $"{色彩原色应用}:{色彩原色应用来源}/" &
                $"{色彩传递应用}:{色彩传递应用来源}/" &
                $"{色彩空间应用}:{色彩空间应用来源}/" &
                $"{色彩范围应用}:{色彩范围应用来源}"
        End Get
    End Property

    ''' <summary>
    ''' 旧 JSON 键兼容回填。四个保留镜像键曾用 hdrDp* 名：hdrDpProfile / hdrDpLevel /
    ''' hdrDpMetadata / hdrDpEnhancementLayer，现改为 reserved* 名。读取时新键优先，
    ''' 新键缺失（仍为类型默认值）时回退旧键；序列化只写新键，旧键不进输出。
    ''' 兼容窗口：随旧配置/旧内核 JSON 一并保留，确认现场无旧数据后可移除。
    ''' </summary>
    Friend Shared Sub 回填旧版保留键(信息 As 媒体信息, 原始JSON As String)
        If 信息 Is Nothing OrElse 信息.流 Is Nothing OrElse String.IsNullOrWhiteSpace(原始JSON) Then Return
        Try
            Using 文档 = JsonDocument.Parse(原始JSON)
                Dim 流数组 As JsonElement
                If Not 文档.RootElement.TryGetProperty("streams", 流数组) OrElse
                   流数组.ValueKind <> JsonValueKind.Array Then Return
                Dim 序号 = 0
                For Each 原生流 In 流数组.EnumerateArray()
                    If 序号 >= 信息.流.Count Then Exit For
                    Dim 模型流 = 信息.流(序号)
                    回填整数(原生流, "hdrDpProfile", 模型流.保留HDR配置档次)
                    回填整数(原生流, "hdrDpLevel", 模型流.保留HDR级别)
                    回填布尔(原生流, "hdrDpMetadata", 模型流.有保留HDR元数据)
                    回填文本(原生流, "hdrDpEnhancementLayer", 模型流.保留增强层)
                    序号 += 1
                Next
            End Using
        Catch
            ' 兼容回填失败不得影响主链路：保留反序列化得到的值。
        End Try
    End Sub

    Private Shared Sub 回填整数(元素 As JsonElement, 旧键 As String, ByRef 目标 As Integer)
        If 目标 <> 0 Then Return
        Dim 旧值 As JsonElement
        If 元素.TryGetProperty(旧键, 旧值) AndAlso 旧值.ValueKind = JsonValueKind.Number Then
            目标 = 旧值.GetInt32()
        End If
    End Sub

    Private Shared Sub 回填布尔(元素 As JsonElement, 旧键 As String, ByRef 目标 As Boolean)
        If 目标 Then Return
        Dim 旧值 As JsonElement
        If 元素.TryGetProperty(旧键, 旧值) AndAlso 旧值.ValueKind = JsonValueKind.True Then
            目标 = True
        End If
    End Sub

    Private Shared Sub 回填文本(元素 As JsonElement, 旧键 As String, ByRef 目标 As String)
        If Not String.IsNullOrEmpty(目标) Then Return
        Dim 旧值 As JsonElement
        If 元素.TryGetProperty(旧键, 旧值) AndAlso 旧值.ValueKind = JsonValueKind.String Then
            目标 = 旧值.GetString()
        End If
    End Sub
End Class

''' <summary>
''' FFF3FP_ProbeSubtitleStreams 的输出：容器顶层信息加与 <see cref="媒体信息.流"/>
''' 同构的字幕轨列表（缺省的视频/音频专属字段保持默认值）。
''' </summary>
Public NotInheritable Class 字幕流探测结果
    <JsonPropertyName("format")>
    Public Property 容器格式 As String = String.Empty
    <JsonPropertyName("formatLongName")>
    Public Property 容器格式全名 As String = String.Empty
    ''' <summary>容器起始时间（秒）。外挂字幕轨没有参考流可供归一化，
    ''' 播放器可据此提示用户用字幕延迟修正非零起点。</summary>
    <JsonPropertyName("startTimeSeconds")>
    Public Property 起始秒 As Double
    <JsonPropertyName("streams")>
    Public Property 流 As 媒体流信息() = Array.Empty(Of 媒体流信息)()
End Class

Public NotInheritable Class 播放器事件参数
    Inherits EventArgs
    Friend Sub New(类型值 As 播放器事件类型, 详情值 As String)
        类型 = 类型值
        详情JSON = If(详情值, "{}")
    End Sub
    Public ReadOnly Property 类型 As 播放器事件类型
    Public ReadOnly Property 详情JSON As String
End Class

''' <summary>首帧呈现事件（FFF3FPEvent::FirstFramePresented=8）的强类型载荷。
''' 原生在每 Open 成功后、第一帧真正上屏时发一次，detail JSON 形如
''' {"presented":1,"total":1,"width":1920,"height":1080}。宿主据此可以点亮窗口/取消
''' “打开中”光标，而不必自己再解析一遍裸 JSON。解析在 <see cref="解析"/> 中完成，
''' 任何缺字段/坏 JSON 都落 0，绝不向播放路径抛异常。</summary>
Public NotInheritable Class 首帧呈现事件参数
    Inherits EventArgs

    Friend Sub New(呈现帧数 As UInteger, 总帧数值 As UInteger, 视频宽 As UInteger, 视频高 As UInteger)
        已呈现帧数 = 呈现帧数
        总帧数 = 总帧数值
        视频宽度 = 视频宽
        视频高度 = 视频高
    End Sub

    Public ReadOnly Property 已呈现帧数 As UInteger
    Public ReadOnly Property 总帧数 As UInteger
    Public ReadOnly Property 视频宽度 As UInteger
    Public ReadOnly Property 视频高度 As UInteger

    ''' <summary>从原生 detail JSON 解析首帧载荷。Friend 以便 FFF.Player.Tests 直接喂真实
    ''' JSON 字符串做回归断言（而不是只断言“不抛”）。任何字段缺失/类型不符/JSON 损坏都
    ''' 让该字段落 0，与原生“best-effort 上报”语义一致。</summary>
    Friend Shared Function 解析(详情JSON As String) As 首帧呈现事件参数
        Dim presented As UInteger = 0
        Dim total As UInteger = 0
        Dim width As UInteger = 0
        Dim height As UInteger = 0
        Try
            Using 文档 = JsonDocument.Parse(If(详情JSON, "{}"))
                Dim 根 = 文档.RootElement
                presented = 读UInt(根, "presented")
                total = 读UInt(根, "total")
                width = 读UInt(根, "width")
                height = 读UInt(根, "height")
            End Using
        Catch
            ' 坏 JSON 不应拖垮首帧路径；返回全 0 的载荷。
        End Try
        Return New 首帧呈现事件参数(presented, total, width, height)
    End Function

    Private Shared Function 读UInt(根 As JsonElement, 键 As String) As UInteger
        Dim 值 As JsonElement
        If Not 根.TryGetProperty(键, 值) Then Return 0
        If 值.ValueKind <> JsonValueKind.Number Then Return 0
        Try
            ' GetUInt64 容纳负号/超大值；钳到 UInteger，避免溢出把坏字节变成大尺寸。
            Dim 原始 = 值.GetUInt64()
            If 原始 > UInteger.MaxValue Then Return UInteger.MaxValue
            Return CUInt(原始)
        Catch
            Return 0
        End Try
    End Function
End Class

Public NotInheritable Class 播放器异常
    Inherits InvalidOperationException
    Friend Sub New(结果码值 As Integer, 消息 As String)
        MyBase.New(消息)
        结果码 = 结果码值
    End Sub
    Public ReadOnly Property 结果码 As Integer
End Class
