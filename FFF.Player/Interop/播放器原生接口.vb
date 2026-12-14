Imports System.Runtime.InteropServices
Imports Microsoft.Win32.SafeHandles

Friend Enum 原生播放器结果 As Integer
    成功 = 0
    参数无效 = -1
    状态无效 = -2
    缓冲区不足 = -3
    原生失败 = -4
    FFmpeg失败 = -5
    设备失败 = -6
    不支持 = -7
    ' 尾部追加：内核 FFFResult::NotFound。环上这是正常回答（"这一趟没有可取的条目"），
    ' 与失败码必须分得开；不知道它的宿主会把 nonzero 一律当失败，行为仍安全。
    未找到 = -8
End Enum

<UnmanagedFunctionPointer(CallingConvention.Cdecl)>
Friend Delegate Sub 原生播放器回调(上下文 As IntPtr, 事件类型 As UInteger, 详情UTF8 As IntPtr)

<StructLayout(LayoutKind.Sequential)>
Friend Structure 原生播放器配置
    ' 字段类型及顺序须与 FFF3FPConfiguration 一致，包括宿主未启用的选项。
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public 输出窗口 As IntPtr
    Public 解码器 As UInteger
    Public 色彩模式 As UInteger
    Public SDR峰值 As Single
    Public HDR峰值 As Single
    Public SDR纸白 As Single
    Public 音频端点UTF8 As IntPtr
    Public 回调 As IntPtr
    Public 回调上下文 As IntPtr
    Public 视频缩放质量 As UInteger
    Public 强制HDR输出 As UInteger
    ' DXGI 适配器索引；-1 按输出窗口所在显示器选择。
    Public 首选适配器索引 As Integer
    ' SDR scRGB 策略：0=关闭；1=在高级色彩显示器上自动处理高位深或广色域 SDR。
    Public SDRscRGB模式 As UInteger
    ' API 17/18 新增：自适应 CPU 预缩放 与 软解线程档位。
    '
    ' ⚠ 这些字段**必须存在**，即使宿主不使用：内核按
    ' size >= sizeof(FFF3FPConfiguration) 校验，缺一个字段就会被
    ' FFF3FP_Create 直接判为 InvalidArgument（result=-1），**会话根本起不来**。
    ' 实测：宿主停在 API 16（80 字节）而内核为 API 18（112 字节）时，
    ' Create 返回 -1，播放器完全无法启动。
    '
    ' 默认值与内核保持一致；宿主未提供 UI 时用这些默认即可。
    ' 0 = 关闭（保持固定线程策略），非 0 = 启用自适应。
    Public 自适应CPU预缩放 As UInteger
    Public 自适应CPU预缩放丢帧百分比 As UInteger
    Public 自适应解码线程 As UInteger
    Public 软解最小线程数 As UInteger
    Public 软解最大线程数 As UInteger
    Public 解码升档丢帧百分比 As UInteger
    Public 解码降档丢帧百分比 As UInteger
End Structure

<StructLayout(LayoutKind.Sequential)>
Friend Structure 原生呈现节律状态
    ' 字段类型与顺序须与内核 FFF3FPPresentPacingStatus 一致；内核按 size/version 校验，
    ' 少写字段会被判 InvalidArgument（与 原生播放器配置 同一类坑）。
    Public 大小 As UInteger
    Public 版本 As UInteger
    ' EnumDisplaySettings 报给内核的面板刷新率。内核过去先把它夹到 120，于是 144Hz
    ' 面板被报成 120；这里是不再修正后的原值。
    Public 声明刷新率 As Single
    ' 由交换链自身的帧统计（SyncRefreshCount 对 SyncQPCTime）反解出的面板周期。
    ' 现在只是观测量：上限的面板那一半用声明刷新率，不用这个数——可变刷新一开，
    ' 它量的就是内容周期本身，拿它当面板等于自己比自己。0 = 还没标定出来。
    Public 标定刷新率 As Single
    Public 帧率上限 As Single        ' 生效中的自动上限 = min(声明刷新率, 该媒体的帧率上界)，非可调
    Public 网格锁定 As UInteger      ' 1 = 上限在岗（字段名沿用，槽位瞄准那一层已删）
    ' 0 = 上限在岗；1 = 走可变刷新路（G-SYNC/FreeSync 自己配速，本层不钳）；
    ' 2 = 上限不可用（没有输出窗口，或取不到声明刷新率）；3 = 这次翻帧由原生窗口移动循环接管。
    Public 让位原因 As UInteger
    ' 上次翻帧的提交间隔相对上限周期（1/帧率上限）的偏差，单位 100ns，正=比上限慢，负=抢在上限之前。
    ' 旧名"瞄格误差"描述的是已删掉的槽位瞄准；字段位置与宽度未动，改名不影响布局。
    Public 上限节奏误差100纳秒 As Long
    ' 结果那半边：屏幕实际停留格数落在 ⌊r⌋/⌈r⌉ 带内（60fps 配 144Hz 就是 2 或 3 格）的
    ' 对账。带内=看着稳；带外（1 格、或 4 格以上）=眼睛说的卡顿。
    Public 停留采样数 As UInt64
    Public 停留带内数 As UInt64
    Public 停留最差偏差格数 As UInt64
    ' 因"片源比面板快"被丢弃的帧（240fps 片配 144Hz 面板）。刻意不并进快照的丢弃计数：
    ' 那个数含义是"管线跟不上媒体时钟"，还会驱动自适应降采样，而面板限死的丢弃不是这回事。
    ' 两个数要并排列出，相加才是总丢弃。
    Public 显示速率丢弃数 As UInt64
    ' 交给了 Present() 但图像从未到达显示器的翻帧数（被更晚的一帧在采样前取代）。
    ' 停留判带没有这个数就没法解释：PresentRefreshCount 只在真上屏那场 vblank 前进，
    ' 从未上屏的翻帧不推进它，于是两三帧会被并成一次"跨 5~7 格"的停留。
    ' ⚠ 字段顺序与内核 FFF3FPPresentPacingStatus 必须逐字一致，且这个结构是**按 size 校验**的：
    '   内核看到调用方声明的 size 比自己的小就返回 InvalidArgument（不写越界，但那一次读取整个失效），
    '   所以内核加尾字段时宿主必须同步重编，两边一起出。
    Public 从未上屏翻帧数 As UInt64
End Structure

<StructLayout(LayoutKind.Sequential)>
Friend Structure 原生播放器快照
    ' ⚠ 字段顺序**必须与 C 侧 FFF3FPSnapshot 逐字段一致**。顺序错了不会报错，
    ' 只会静默读出错位的值 —— 曾经发生过：IAMF 三字段被追加到末尾（C 侧在第 26-28 位），
    ' 于是其后约 30 个字段全部偏移，UI 显示的是别的字段内容。
    ' 改动本结构体后，用 tools 里的快照布局校验确认与 C 侧一致。
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public 状态 As UInteger
    Public 解码器 As UInteger
    Public 请求色彩模式 As UInteger
    Public 实际色彩模式 As UInteger
    Public 位置100纳秒 As Long
    Public 时长100纳秒 As Long
    Public 帧序号 As Long
    Public 原始帧PTS As Long
    Public 帧时间基分子 As Integer
    Public 帧时间基分母 As Integer
    Public 当前视频流 As Integer
    Public 当前音频流 As Integer
    Public 视频宽度 As UInteger
    Public 视频高度 As UInteger
    Public 是HDR源 As UInteger
    Public 正在使用外部音轨 As UInteger
    Public 外部音轨偏移100纳秒 As Long
    Public 已解码视频帧数 As ULong
    Public 已呈现视频帧数 As ULong
    Public 已丢弃视频帧数 As ULong
    Public 视频队列帧数 As UInteger
    Public 源峰值尼特 As UInteger
    Public 已解码音频帧数 As ULong
    Public 音频位置100纳秒 As Long
    Public 音频缓冲100纳秒 As Long
    Public 音频欠载次数 As ULong
    Public 音频时间戳抖动帧数 As ULong
    Public 音频不连续次数 As ULong
    Public 音频插入静音帧数 As ULong
    Public 音频丢弃重叠帧数 As ULong
    Public 已合并视频帧数 As ULong
    Public 音频拒绝帧数 As ULong
    Public 交换链呈现次数 As ULong
    Public 呈现等待100纳秒 As ULong
    Public 设备锁等待100纳秒 As ULong
    Public 硬件传输100纳秒 As ULong
    Public 软件转换100纳秒 As ULong
    Public 视频实时比特率 As ULong
    Public 音频实时比特率 As ULong
    Public 视频输出位深度 As UInteger
    Public 视频缩放模式 As UInteger
    Public 时间轴代次 As ULong
    Public HDR格式 As UInteger
    Public 兼容HDR格式 As UInteger
    Public HDR处理路径 As UInteger
    ' 保留的旧 ABI 槽位：布局必须与 FFF3FPSnapshot 一致，恒为 0。
    Public 保留HDR配置档次 As UInteger
    Public 保留HDR级别 As UInteger
    Public 有保留HDR元数据 As UInteger
    Public 有保留增强层 As UInteger
    Public 保留增强层类型 As UInteger
    Public 动态HDR元数据有效 As UInteger
    Public HDR回退有效 As UInteger
    Public 显示器最小亮度毫尼特 As UInteger
    Public 显示器峰值尼特 As UInteger
    Public 显示器全屏峰值尼特 As UInteger
    Public HDR有效目标峰值尼特 As UInteger
    ' ST 2094-40 动态元数据诊断。
    Public 动态HDR元数据窗口数 As UInteger
    Public 动态HDR元数据回退 As UInteger
    Public 动态HDR元数据序号 As ULong
    Public 动态HDR元数据保持帧数 As ULong
    Public 动态HDR元数据目标尼特 As UInteger
    ' IAMF声道数表示渲染目标，IAMF内容声道数表示文件声明的声道数。
    Public IAMF已接管 As UInteger
    Public IAMF声道数 As UInteger
    Public IAMF声场系统 As Integer

    ' 视频纹理上传耗时，单位为 100 纳秒。
    Public 视频上传100纳秒 As ULong
    ' 例：7.1 内容按 7.1.4 渲染，libiamf 会把多出的 4 个声道填成**数字静音**
    ' （实测峰值 -inf），所以这不是"上混出假内容"，但 UI 应显示内容而非渲染目标 ——
    ' 否则 7.1 素材会显示成 7.1.4，而实际有 4 只音箱不出声。
    Public IAMF内容声道数 As UInteger
    ' IAMF 渲染模式：0=扬声器布局；1=HRTF 双耳立体声。
    Public IAMF双耳渲染 As UInteger
    ' 非 IAMF 多声道音轨使用 HRTF 双耳渲染时为 1，否则为矩阵混音。
    Public 音频双耳渲染 As UInteger
    ' 内嵌音轨延迟：正值表示声音落后于画面，与外部音轨偏移独立。
    Public 音频延迟100纳秒 As Long
    ' 上传路径拆分计量，单位同为 100 纳秒。视频上传100纳秒是整段上传步骤的总耗时，
    ' 实测发现它是三种性质不同的开销共用一个数：
    '   上传映射等待 - Map() 调用本身。D3D11 的 Map 不带 DO_NOT_WAIT 时会阻塞到
    '                  GPU 用完被映射的资源，所以"等上一帧画完"的代价落在这里。
    '   上传复制     - 逐行 memcpy（平面/半平面臂）或 UpdateSubresource（打包/半浮点臂），
    '                  即真正在搬的字节。
    '   余数         - Unmap / CopyResource / 驱动提交，仍在视频上传100纳秒内，未再拆分。
    Public 上传映射等待100纳秒 As ULong
    Public 上传复制100纳秒 As ULong
    ' 上传前降档策略在 CPU 侧做的 sws_scale 重采样。它跑在视频上传100纳秒**之外**，
    ' 此前没有任何指标，这正是那条策略"数字上省 90%、播放反而更慢"却能蒙混过关的原因。
    Public 降档重采样100纳秒 As ULong
    ' 实际执行过的缩放链 pass 累计数。差值除以呈现帧数即每帧 pass 数；缩放链是逐级减半
    ' 构建的，所以极端降采样会在这里暴露成 GPU 绘制代价，而不是藏在上传数字里。
    Public 缩放链趟数 As ULong
    ' 上传复制的真实字节数与上传次数。上传复制时长单独存在时换不成带宽：之前的每一个
    ' GB/s 都是拿"理论帧大小"（宽×高×1.5×每样本字节）除以**每呈现帧**的耗时，两个操作数
    ' 都是推测 —— 8K 那臂每秒丢 16 帧只呈现 41 帧，被丢掉的那些有没有上传过快照里没写，
    ' 所以分母用 41 还是 57 会让带宽差 1.39 倍。有了这两个数，字节/次和字节/时长都是量的。
    Public 上传次数 As ULong
    Public 上传复制字节 As ULong
    ' 上一帧走的是哪条上传分支：0 = 还没上传过，1 = 平面 STAGING + Map(WRITE)（≥4K 那档，
    ' 2026-10-20 起仅 FFF3FP_UPLOAD_FORCE_STAGING=1 时走），
    ' 2 = 平面 DYNAMIC + Map(WRITE_DISCARD)（<4K 那档，2026-10-20 起的默认），
    ' 3 = 打包 UpdateSubresource，4 = 半浮点，5 = RGB，6 = env 门控 A/B 臂，
    ' 7 = D3D11VA 硬解帧 GPU 直贴（CopySubresourceRegion，无 Map；上传时长即拷贝时长，
    ' 字节数按 NV12/P010/P016 贴图大小记，带宽列与其他分支可比）。
    ' 这些分支搬的字节数和内存类型都不一样，之前无法区分。
    ' 分支 3/4 的字节数由驱动掌握，此处不记，靠本字段识别而不是混进平均值。
    Public 上传路径 As UInteger
    ' 流水线各段累计耗时，单位同为 100 纳秒。此前这些段没有任何指标，
    ' 回归无法与上传/解码代价区分：
    '   视频解码耗时   - 视频解码（通用/硬解臂 + 软解工作线程两臂都记，
    '                    只包实际 send/receive 解码工作，不含排队等待）。
    '   解复用读取耗时 - demux av_read_frame 调用；背压 Sleep(1) 不计入。
    '   真HDR合成耗时 / 超分合成耗时 - DrawCachedVideo 内的 ApplyTrueHdr /
    '                    ApplySuperResolution 两次 blit。
    '   主绘制耗时     - 整个 DrawWithShader 调用（含内部状态设置与最终 Draw）。
    '   缩放通道耗时   - 每次 ExecuteScalePass（含状态设置与 Draw）。
    Public 视频解码耗时100纳秒 As ULong
    Public 解复用读取耗时100纳秒 As ULong
    Public 真HDR合成耗时100纳秒 As ULong
    Public 超分合成耗时100纳秒 As ULong
    Public 主绘制耗时100纳秒 As ULong
    Public 缩放通道耗时100纳秒 As ULong
    Public 传入数据包异常 As ULong
    Public 时间戳异常 As ULong
    Public 读取过慢 As ULong
    Public 读取错误 As ULong
    Public 解码错误 As ULong
    Public 数据未写入 As ULong
    Public 已读取范围100纳秒 As Long
    Public 已知总时长 As UInteger
    Public 等待文件写入 As UInteger
    Public 播放速度 As Double
    Public 音频故障次数 As ULong
    ' 音频源码直通（内核中性缝的尾追加三字段，2026-11-07）：
    '   音频直通已接管 —— 1 = 直通通道拥有当前音轨（模块打包标准码流 burst、
    '                     独占非 PCM 端点），0 = 常规解码。模块缺席恒 0（静默回退
    '                     是"今天的模样"，不是故障分支）。
    '   音频直通模式   —— 实际生效的路由：0=解码折叠，1=码流直通；2 为
    '                     HT 端点共享模式预留（P4），本通道不会写出。
    '                     （宿主偏好 自动/强制/关 走 FFF3FP_SetAudioPassthroughMode，
    '                     与这里的"生效路由"是两根轴，两处注释各自点明。）
    '   音频直通编解码 —— 接管轨的内核编解码枚举（FFF3FPAudioPassthroughCodec），
    '                     未接管为 0。
    Public 音频直通已接管 As UInteger
    Public 音频直通模式 As UInteger
    Public 音频直通编解码 As Integer
    ' 解码跳帧的生效状态（2026-12-08 尾追加）：
    '   档位 —— 0=全解，1=仅丢非参考帧，2=仅解关键帧。
    '   原因 —— 位 0=确认解码瓶颈，位 1=确认呈现瓶颈；档位为 0 时为 0。
    ' 暂停/seek 时内核临时回到全解，所以档位读 0；播放策略仍保留到恢复的那一 tick。
    Public 解码跳帧档位 As UInteger
    Public 解码跳帧原因 As UInteger
    ' 授权音频模块门（2026-12-14 尾追加，快照 v25）：
    '   需要授权模块 —— 授权音轨优先使用模块，模块不可用时回退到 FFmpeg 基础解码。
    '     仅两条路径均失败时为 1。开放编码及回退成功时为 0，模块原因也为 0。
    '   模块原因 —— 0=无，1=未安装，2=未授权，3=打开失败，4=解码失败，5=直通失败。
    Public 需要授权模块 As UInteger
    Public 音频模块原因 As UInteger
End Structure

<StructLayout(LayoutKind.Sequential)>
Friend Structure 原生图片信息
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public 帧数 As Integer              ' <0 未知
    Public 循环次数 As Integer          ' 0=无限, -1=不循环, >0=次数; <0 未知
    Public 标志 As UInteger             ' 原生图片标志.*
    Public 旋转四分之一圈 As UInteger   ' 0..3；&HFFFFFFFF 未知
    Public 源像素格式 As Integer
    Public 源位深 As UInteger
    Public ICC配置字节数 As UInteger
    Public 色彩原色 As Integer
    Public 色彩空间 As Integer
    Public 色彩传递 As Integer
    ' 与 C 侧 `std::uint32_t reserved[4]` 对齐。用四个独立字段而不是 ByValArray，
    ' 免去数组封送与初始化要求，布局仍是连续的 16 字节。
    Public 保留1 As UInteger
    Public 保留2 As UInteger
    Public 保留3 As UInteger
    Public 保留4 As UInteger
End Structure

''' <summary>IAMF 声场系统（对应 C 侧 IAMF_SoundSystem / 原生解码器的解码输出布局）。
''' 名称按 AOM IAMF 规范的 "Upper+Middle+Bottom" 记法写出，括号内为声道数。</summary>
Friend Module 原生IAMF声场系统
    Public Const 立体声 As Integer = 0            ' 0+2+0, 2
    Public Const 五点一 As Integer = 1            ' 0+5+0, 6
    Public Const 七点一 As Integer = 2            ' 2+5+0, 8
    Public Const 四点零五点一 As Integer = 3      ' 4+5+0, 10
    Public Const 七点一加一 As Integer = 4        ' 4+7+0, 11
    Public Const 七点一点四 As Integer = 5        ' 3+7+0, 12
    Public Const 九点一点四 As Integer = 6        ' 4+9+0, 14
    Public Const 九点一点六 As Integer = 7        ' 9+10+... 24（库实测 24）
    Public Const 五点一点二 As Integer = 8        ' 2+5+0, 8（扩展）
    Public Const 七点一点二 As Integer = 9        ' 2+7+0, 12（扩展）
    Public Const 七点一点二可替 As Integer = 10   ' 3+7+0, 10（扩展）
    Public Const 三点一点二 As Integer = 11       ' 3+1+2, 6（扩展）
    Public Const 单声道 As Integer = 12           ' 1+0+0, 1
    Public Const 九点一点六可替 As Integer = 13   ' 9+1+6, 16（扩展）
    Public Const 七点一点五点四 As Integer = 14   ' 7+1+6, 16（扩展）

    ''' <summary>取便于显示的布局名，如 "7.1.4"。未知索引返回空串。</summary>
    Friend Function 布局名(索引 As Integer) As String
        Select Case 索引
            Case 立体声 : Return "2.0"
            Case 五点一 : Return "5.1"
            Case 七点一 : Return "7.1"
            Case 四点零五点一 : Return "5.1.4"
            Case 七点一加一 : Return "7.1.1"
            Case 七点一点四 : Return "7.1.4"
            Case 九点一点四 : Return "9.1.4"
            Case 九点一点六 : Return "9.1.6"
            Case 五点一点二 : Return "5.1.2"
            Case 七点一点二 : Return "7.1.2"
            Case 七点一点二可替 : Return "7.1.2"
            Case 三点一点二 : Return "3.1.2"
            Case 单声道 : Return "1.0"
            Case 九点一点六可替 : Return "9.1.6"
            Case 七点一点五点四 : Return "7.1.5.4"
            Case Else : Return String.Empty
        End Select
    End Function
End Module
Friend Module 原生图片标志
    Public Const 静态 As UInteger = &H1UI
    Public Const 动画 As UInteger = &H2UI
    Public Const 多帧 As UInteger = &H4UI
    Public Const 含透明 As UInteger = &H8UI
    Public Const 含ICC As UInteger = &H10UI
    Public Const 含旋转 As UInteger = &H20UI
    Public Const 广色域 As UInteger = &H40UI
End Module

<StructLayout(LayoutKind.Sequential)>
Friend Structure 原生视频像素探针
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public X As UInteger
    Public Y As UInteger
    Public 红 As Single
    Public 绿 As Single
    Public 蓝 As Single
    Public Alpha As Single
    Public 视频缩放模式 As UInteger
    Public 输出位深度 As UInteger
    Public 色彩模式 As UInteger
    Public 保留 As UInteger
End Structure

<StructLayout(LayoutKind.Sequential)>
Friend Structure 原生音频峰值
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public 声道数 As UInteger
    Public 输入声道数 As UInteger
    Public 峰值1 As Single
    Public 峰值2 As Single
    Public 峰值3 As Single
    Public 峰值4 As Single
    Public 峰值5 As Single
    Public 峰值6 As Single
    Public 峰值7 As Single
    Public 峰值8 As Single
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=8)>
    Public 输入峰值 As Single()
End Structure


' ---- ASR 音频 tap（FFF.Player.AudioTap.h，可选导出） ----
' 内核新增面：旧内核没有这四个入口时能力属性答 False，AI 字幕整条通路静默降级。
' 结构是纯 POD，禁止出现任何 FFmpeg 类型；声道位置是 AVChannel 值（-1 = 无此槽）。

Friend Module 音频Tap常量
    Public Const 音频Tap版本 As UInteger = 1UI
    Public Const 音频Tap最大声道数 As Integer = 24
    Public Const 音频Tap默认环字节数 As UInteger = 32UI * 1024UI * 1024UI
    Public Const 音频Tap最小环字节数 As UInteger = 1UI * 1024UI * 1024UI
    Public Const 音频Tap最大环字节数 As UInteger = 256UI * 1024UI * 1024UI
End Module

<StructLayout(LayoutKind.Sequential)>
Friend Structure 原生音频Tap配置
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public 环容量字节 As UInteger   ' 0 = 默认；内核钳到 [最小, 最大] 并向上取 2 的幂
    Public 标志 As UInteger         ' 0 = 播放端 PCM；1500–24000 = 优先预读的毫秒数
End Structure

<StructLayout(LayoutKind.Sequential)>
Friend Structure 原生音频Tap块
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public 已写字节数 As UInteger
    Public 需要字节数 As UInteger
    Public 代次 As ULong
    Public 位置100纳秒 As Long      ' 首样本媒体位置；INT64_MIN = 无时间戳
    Public 帧数 As UInteger
    Public 采样率 As UInteger
    Public 声道数 As UInteger
    <MarshalAs(UnmanagedType.ByValArray, SizeConst:=24)>
    Public 声道位置 As Integer()    ' AVChannel 值；-1 = 无此槽
    Public 采样格式 As Integer      ' AVSampleFormat
End Structure

<StructLayout(LayoutKind.Sequential)>
Friend Structure 原生音频Tap统计
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public 已产块数 As ULong
    Public 已丢块数 As ULong
    Public 缓冲字节数 As ULong
End Structure

<Flags>
Friend Enum 原生位图字幕标志 As UInteger
    无 = 0
    清除 = 1
    流结束 = 2
    强制 = 4
    仍需读取 = 8
    未变化 = 16
End Enum

<StructLayout(LayoutKind.Sequential)>
Friend Structure 原生位图字幕帧
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public 标志 As 原生位图字幕标志
    Public 保留 As UInteger
    Public 开始100纳秒 As Long
    Public 结束100纳秒 As Long
    Public 画布宽度 As Integer
    Public 画布高度 As Integer
    Public X As Integer
    Public Y As Integer
    Public 宽度 As Integer
    Public 高度 As Integer
    Public 行跨度 As Integer
    Public 像素字节数 As UInteger
    Public 序号 As Long
End Structure

Friend Enum 原生定时文字命令类型 As UInteger
    文字 = 1
    位图 = 2
End Enum

<Flags>
Friend Enum 原生定时文字标志 As UInteger
    无 = 0
    粗体 = 1
    斜体 = 2
    下划线 = 4
    删除线 = 8
    HDR高亮位图 = 16
    软阴影 = 32
End Enum

Friend Enum 原生定时文字对齐 As UInteger
    靠前 = 0
    居中 = 1
    靠后 = 2
End Enum

Friend Enum 原生定时文字图层槽位 As UInteger
    字幕 = 0
    弹幕 = 1
    播放器信息 = 2
    歌词 = 3
End Enum

<StructLayout(LayoutKind.Sequential)>
Friend Structure 原生定时文字命令
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public 类型 As 原生定时文字命令类型
    Public 标志 As 原生定时文字标志
    Public X As Single
    Public Y As Single
    Public 宽度 As Single
    Public 高度 As Single
    Public 前景色ARGB As UInteger
    Public 描边色ARGB As UInteger
    Public 字号 As Single
    Public 描边宽度 As Single
    Public 水平对齐 As 原生定时文字对齐
    Public 垂直对齐 As 原生定时文字对齐
    Public 文本UTF8 As IntPtr
    Public 字体UTF8 As IntPtr
    Public 位图BGRA As IntPtr
    Public 位图宽度 As UInteger
    Public 位图高度 As UInteger
    Public 位图行跨度 As UInteger
    Public 位图字节数 As UInteger
    Public 内容标识 As ULong
    Public 阴影色ARGB As UInteger
    Public 阴影X偏移 As Single
    Public 阴影Y偏移 As Single
    Public 保留 As UInteger
End Structure

<StructLayout(LayoutKind.Sequential)>
Friend Structure 原生定时文字测量
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public 布局高度 As Single
    Public 可见顶部 As Single
    Public 可见底部 As Single
End Structure

<StructLayout(LayoutKind.Sequential)>
Friend Structure 原生定时文字图层
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public 画布宽度 As UInteger
    Public 画布高度 As UInteger
    Public 命令数 As UInteger
    Public 图层槽位 As 原生定时文字图层槽位
    Public 序号 As ULong
    Public 命令 As IntPtr
    Public 目标帧率 As Single
    Public 保留2 As UInteger
    Public 封面毛玻璃半径 As Single
    Public 封面毛玻璃次数 As UInteger
    Public 封面毛玻璃下采样倍率 As UInteger
    Public 封面毛玻璃遮罩颜色ARGB As UInteger
    Public 封面区域宽度百分比 As Single
    Public 歌词区域宽度百分比 As Single
    Public 封面区域左内边距百分比 As Single
    Public 封面区域垂直内边距百分比 As Single
    Public 封面区域右内边距百分比 As Single
End Structure

<StructLayout(LayoutKind.Sequential)>
Friend Structure 原生定时文字状态
    Public 大小 As UInteger
    Public 版本 As UInteger
    Public 已提交序号 As ULong
    Public 已绘制序号 As ULong
    Public 命令数 As UInteger
    Public 画布宽度 As UInteger
    Public 画布高度 As UInteger
    Public 图层呈现帧数 As UInteger
    Public 可见像素数 As ULong
    Public 精灵缓存命中次数 As ULong
    Public 精灵缓存未命中次数 As ULong
    Public 后备缓冲获取次数 As ULong
    Public 合成像素着色器调用次数 As ULong
End Structure

Friend NotInheritable Class 播放器原生句柄
    Inherits SafeHandleZeroOrMinusOneIsInvalid
    Private 回调句柄 As GCHandle

    Friend Sub New(原生指针 As IntPtr, 持有回调 As GCHandle)
        MyBase.New(True)
        SetHandle(原生指针)
        回调句柄 = 持有回调
    End Sub

    Protected Overrides Function ReleaseHandle() As Boolean
        播放器原生接口.FFF3FP_Destroy(handle)
        If 回调句柄.IsAllocated Then 回调句柄.Free()
        Return True
    End Function
End Class

Friend NotInheritable Class 位图字幕原生句柄
    Inherits SafeHandleZeroOrMinusOneIsInvalid

    Friend Sub New(原生指针 As IntPtr)
        MyBase.New(True)
        SetHandle(原生指针)
    End Sub

    Protected Overrides Function ReleaseHandle() As Boolean
        播放器原生接口.FFF3FP_DestroyBitmapSubtitle(handle)
        Return True
    End Function
End Class

Friend NotInheritable Class ASS字幕原生句柄
    Inherits SafeHandleZeroOrMinusOneIsInvalid

    Friend Sub New(原生指针 As IntPtr)
        MyBase.New(True)
        SetHandle(原生指针)
    End Sub

    Protected Overrides Function ReleaseHandle() As Boolean
        播放器原生接口.FFF3FP_DestroyAssSubtitle(handle)
        Return True
    End Function
End Class

Friend Module 播放器原生接口
    Friend Const 动态库名称 As String = "FFF.Native.dll"

    ' 进程持有一个库引用，保证已缓存委托的函数指针有效。
    Private ReadOnly 可选导出库句柄 As IntPtr = 加载可选导出库()

    Private Function 加载可选导出库() As IntPtr
        Dim 句柄 As IntPtr
        Try
            If NativeLibrary.TryLoad(动态库名称, GetType(播放器原生接口).Assembly, Nothing, 句柄) Then Return 句柄
        Catch ex As BadImageFormatException
            ' 库的架构或格式不兼容，按能力不可用处理。
        End Try
        Return IntPtr.Zero
    End Function

    Private Function 解析可选导出(Of T As Class)(名称 As String) As T
        If 可选导出库句柄 = IntPtr.Zero Then Return Nothing
        Dim 地址 As IntPtr
        If Not NativeLibrary.TryGetExport(可选导出库句柄, 名称, 地址) Then Return Nothing
        Return Marshal.GetDelegateForFunctionPointer(Of T)(地址)
    End Function

    ' 可选导出统一动态解析；未提供入口时由调用方回退。
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 探测字幕流原型(路径UTF8 As IntPtr, 输出UTF8 As IntPtr,
        输出大小 As UInteger, ByRef 必需大小 As UInteger) As 原生播放器结果

    Private ReadOnly 探测字幕流函数 As 探测字幕流原型 = 解析可选导出(Of 探测字幕流原型)("FFF3FP_ProbeSubtitleStreams")

    ''' <summary>当前内核是否提供字幕流探测能力（旧内核返回 False）。</summary>
    Friend ReadOnly Property 支持字幕流探测 As Boolean
        Get
            Return 探测字幕流函数 IsNot Nothing
        End Get
    End Property

    ' 空间场景与 IAMF 元素增益都是 additive 导出：旧内核没有它们时，
    ' 声航窗口按“不支持”隐藏，不发生启动崩溃。
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 取空间场景原型(播放器 As IntPtr, 场景 As IntPtr) As 原生播放器结果

    Private ReadOnly 取空间场景函数 As 取空间场景原型 =
        解析可选导出(Of 取空间场景原型)("FFF3FP_GetSpatialScene")

    Friend ReadOnly Property 支持空间场景 As Boolean
        Get
            Return 取空间场景函数 IsNot Nothing
        End Get
    End Property

    Friend Function 读取空间场景(播放器 As IntPtr, 场景 As IntPtr) As 原生播放器结果
        Dim 函数 = 取空间场景函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 场景)
    End Function

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设置空间元素增益原型(
        播放器 As IntPtr, 元素标识 As UInteger, 增益Db As Single) As 原生播放器结果

    Private ReadOnly 设置空间元素增益函数 As 设置空间元素增益原型 =
        解析可选导出(Of 设置空间元素增益原型)("FFF3FP_SetSpatialElementGain")

    Friend ReadOnly Property 支持空间元素增益 As Boolean
        Get
            Return 设置空间元素增益函数 IsNot Nothing
        End Get
    End Property

    Friend Function 设置空间元素增益(播放器 As IntPtr, 元素标识 As UInteger,
                                       增益Db As Single) As 原生播放器结果
        Dim 函数 = 设置空间元素增益函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 元素标识, 增益Db)
    End Function

    ' 统一引擎的渲染参数（监听/路由/对象/HOA/低音/限幅/HRTF）与能力位。
    ' 与 C 侧 FFF3FPSpatialRenderConfig / Capabilities / Meter 逐字段一致；
    ' 内核按 size/version 校验，字段顺序错位不会报错，只会读到别的数。
    <StructLayout(LayoutKind.Sequential)>
    Friend Structure 原生空间渲染配置
        Public 大小 As UInteger
        Public 版本 As UInteger
        Public 主增益Db As Single
        Public 头宽缩放 As Single
        Public 耳高 As Single
        Public 双耳时差缩放 As Single
        Public 亮度Db As Single
        Public 交叉馈送 As Single
        Public 低音管理 As UInteger
        Public 低音分频Hz As Single
        Public 低音增益Db As Single
        Public 限幅器 As UInteger
        Public 限幅阈值Db As Single
        Public 限幅释放Ms As Single
        ' --- 版本 2 ---
        Public 声床策略 As UInteger
        Public HOA最大阶数 As UInteger
        Public 单声道检查 As UInteger
        Public 对象宽度缩放 As Single
        Public 对象扩散缩放 As Single
        Public 保留 As UInteger
    End Structure

    <StructLayout(LayoutKind.Sequential)>
    Friend Structure 原生空间渲染能力
        Public 大小 As UInteger
        Public 版本 As UInteger
        Public 耳机 As UInteger
        Public 低音管理 As UInteger
        Public 限幅器 As UInteger
        Public HRTF As UInteger
        Public HRTF个性化 As UInteger
        Public 头部追踪 As UInteger
        Public 房间校正 As UInteger
        Public 响度 As UInteger
        ' --- 版本 2 ---
        Public 声床策略 As UInteger
        Public HOA As UInteger
        Public 对象宽度 As UInteger
        Public 对象扩散 As UInteger
        Public 电平表 As UInteger
        Public 单声道检查 As UInteger
        Public 输出声道数 As UInteger
        Public 渲染声道数 As UInteger
        Public 采样率 As UInteger
        Public 保留 As UInteger
    End Structure

    <StructLayout(LayoutKind.Sequential)>
    Friend Structure 原生空间渲染电平
        Public 大小 As UInteger
        Public 版本 As UInteger
        Public 声道数 As UInteger
        Public 削波计数 As UInteger
        Public 输入峰值 As Single
        Public 输出峰值 As Single
        Public 输出Rms As Single
        Public 限幅衰减Db As Single
        Public LFE峰值 As Single
        <MarshalAs(UnmanagedType.ByValArray, SizeConst:=24)>
        Public 声道峰值 As Single()
    End Structure

    ''' <summary>IAMF 流声明的事实：Mix Presentation 响度元数据与当前归一化增量。</summary>
    Friend Structure 原生空间Iamf信息
        Public 大小 As UInteger
        Public 版本 As UInteger
        Public 激活 As UInteger
        Public 呈现Id As UInteger
        Public 子混音索引 As UInteger
        Public 内容声道数 As UInteger
        Public 已声明响度 As UInteger
        Public 有真峰值 As UInteger
        Public 综合响度Lkfs As Single
        Public 数字峰值Dbfs As Single
        Public 真峰值Dbtp As Single
        Public 响度范围Lu As UInteger
        Public 归一化目标Lkfs As Single
        Public 归一化增量Db As Single
    End Structure

    ''' <summary>单个元素的监听状态与上一帧电平；峰值/RMS 在推子后、求和前测量。</summary>
    <StructLayout(LayoutKind.Sequential)>
    Friend Structure 原生空间元素电平
        Public 大小 As UInteger
        Public 版本 As UInteger
        Public 标识 As UInteger
        Public 类型 As UInteger
        Public 声道数 As UInteger
        Public 静音 As UInteger
        Public 独奏 As UInteger
        Public 增量Db As Single
        Public 峰值 As Single
        Public Rms As Single
        Public 保留 As UInteger
    End Structure

    ''' <summary>BS.1770 节目响度与真峰值；valid 在首个 400 ms 块后置 1。</summary>
    <StructLayout(LayoutKind.Sequential)>
    Friend Structure 原生空间响度电平
        Public 大小 As UInteger
        Public 版本 As UInteger
        Public 有效 As UInteger
        Public 声道数 As UInteger
        Public 块数 As UInteger
        Public 瞬时Lufs As Single
        Public 短时Lufs As Single
        Public 综合Lufs As Single
        Public 响度范围Lu As Single
        Public 真峰值Dbtp As Single
        Public 最大真峰值Dbtp As Single
        Public 样本峰值Dbfs As Single
        Public 保留 As UInteger
    End Structure

    ''' <summary>逐元素 BS.1770 读数；valid 在该元素产生 400 ms 后置 1。</summary>
    <StructLayout(LayoutKind.Sequential)>
    Friend Structure 原生空间元素响度
        Public 大小 As UInteger
        Public 版本 As UInteger
        Public 标识 As UInteger
        Public 声道数 As UInteger
        Public 有效 As UInteger
        Public 瞬时Lufs As Single
        Public 综合Lufs As Single
        Public 真峰值Dbtp As Single
        Public 块数 As UInteger
        Public 保留 As UInteger
    End Structure

    ''' <summary>IAMF Mix Presentation 列表项；active 标记当前解码。</summary>
    <StructLayout(LayoutKind.Sequential)>
    Friend Structure 原生Iamf呈现
        Public 大小 As UInteger
        Public 版本 As UInteger
        Public 标识 As UInteger
        Public 元素数 As UInteger
        Public 当前 As UInteger
        Public 保留1 As UInteger
        Public 保留2 As UInteger
        Public 保留3 As UInteger
    End Structure

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 取空间渲染配置原型(播放器 As IntPtr, 配置 As IntPtr) As 原生播放器结果

    Private ReadOnly 取空间渲染配置函数 As 取空间渲染配置原型 =
        解析可选导出(Of 取空间渲染配置原型)("FFF3FP_GetSpatialRenderConfig")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设空间渲染配置原型(播放器 As IntPtr, 配置 As IntPtr) As 原生播放器结果

    Private ReadOnly 设空间渲染配置函数 As 设空间渲染配置原型 =
        解析可选导出(Of 设空间渲染配置原型)("FFF3FP_SetSpatialRenderConfig")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 取空间渲染能力原型(播放器 As IntPtr, 能力 As IntPtr) As 原生播放器结果

    Private ReadOnly 取空间渲染能力函数 As 取空间渲染能力原型 =
        解析可选导出(Of 取空间渲染能力原型)("FFF3FP_GetSpatialRenderCapabilities")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 取空间渲染电平原型(播放器 As IntPtr, 电平 As IntPtr) As 原生播放器结果

    Private ReadOnly 取空间渲染电平函数 As 取空间渲染电平原型 =
        解析可选导出(Of 取空间渲染电平原型)("FFF3FP_GetSpatialRenderMeter")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 重置空间渲染电平原型(播放器 As IntPtr) As 原生播放器结果

    Private ReadOnly 重置空间渲染电平函数 As 重置空间渲染电平原型 =
        解析可选导出(Of 重置空间渲染电平原型)("FFF3FP_ResetSpatialRenderMeter")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 取空间元素电平数量原型(播放器 As IntPtr, ByRef 数量 As UInteger) As 原生播放器结果

    Private ReadOnly 取空间元素电平数量函数 As 取空间元素电平数量原型 =
        解析可选导出(Of 取空间元素电平数量原型)("FFF3FP_GetSpatialElementMeterCount")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 取空间元素电平原型(播放器 As IntPtr, 索引 As UInteger, 电平 As IntPtr) As 原生播放器结果

    Private ReadOnly 取空间元素电平函数 As 取空间元素电平原型 =
        解析可选导出(Of 取空间元素电平原型)("FFF3FP_GetSpatialElementMeter")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设空间元素静音原型(播放器 As IntPtr, 标识 As UInteger, 静音 As UInteger) As 原生播放器结果

    Private ReadOnly 设空间元素静音函数 As 设空间元素静音原型 =
        解析可选导出(Of 设空间元素静音原型)("FFF3FP_SetSpatialElementMute")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设空间元素独奏原型(播放器 As IntPtr, 标识 As UInteger, 独奏 As UInteger) As 原生播放器结果

    Private ReadOnly 设空间元素独奏函数 As 设空间元素独奏原型 =
        解析可选导出(Of 设空间元素独奏原型)("FFF3FP_SetSpatialElementSolo")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 清除空间元素独奏原型(播放器 As IntPtr) As 原生播放器结果

    Private ReadOnly 清除空间元素独奏函数 As 清除空间元素独奏原型 =
        解析可选导出(Of 清除空间元素独奏原型)("FFF3FP_ClearSpatialElementSolo")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 取空间响度电平原型(播放器 As IntPtr, 电平 As IntPtr) As 原生播放器结果

    Private ReadOnly 取空间响度电平函数 As 取空间响度电平原型 =
        解析可选导出(Of 取空间响度电平原型)("FFF3FP_GetSpatialLoudnessMeter")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 重置空间响度电平原型(播放器 As IntPtr) As 原生播放器结果

    Private ReadOnly 重置空间响度电平函数 As 重置空间响度电平原型 =
        解析可选导出(Of 重置空间响度电平原型)("FFF3FP_ResetSpatialLoudnessMeter")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 取空间元素响度原型(播放器 As IntPtr, 标识 As UInteger, 响度 As IntPtr) As 原生播放器结果

    Private ReadOnly 取空间元素响度函数 As 取空间元素响度原型 =
        解析可选导出(Of 取空间元素响度原型)("FFF3FP_GetSpatialElementLoudness")

    <StructLayout(LayoutKind.Sequential)>
    Friend Structure 原生扬声器校准
        Public 大小 As UInteger
        Public 版本 As UInteger
        Public 扬声器 As UInteger
        Public 启用 As UInteger
        Public 微调Db As Single
        Public 延迟Ms As Single
        Public 低音送出 As UInteger
        Public 低音送出Db As Single
        Public 保留 As UInteger
    End Structure

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 取空间扬声器布局原型(声道数 As UInteger, 布局 As IntPtr) As 原生播放器结果

    Private ReadOnly 取空间扬声器布局函数 As 取空间扬声器布局原型 =
        解析可选导出(Of 取空间扬声器布局原型)("FFF3FP_GetSpatialSpeakerLayout")

    Friend ReadOnly Property 支持空间扬声器布局 As Boolean
        Get
            Return 取空间扬声器布局函数 IsNot Nothing
        End Get
    End Property

    Friend Function 读取空间扬声器布局(声道数 As UInteger, 布局 As IntPtr) As 原生播放器结果
        Dim 函数 = 取空间扬声器布局函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(声道数, 布局)
    End Function

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 取扬声器校准数量原型(播放器 As IntPtr, ByRef 数量 As UInteger) As 原生播放器结果

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 取空间Iamf呈现数量原型(播放器 As IntPtr, ByRef 数量 As UInteger) As 原生播放器结果

    Private ReadOnly 取空间Iamf呈现数量函数 As 取空间Iamf呈现数量原型 =
        解析可选导出(Of 取空间Iamf呈现数量原型)("FFF3FP_GetSpatialIamfPresentationCount")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 取空间Iamf呈现原型(播放器 As IntPtr, 索引 As UInteger, 呈现 As IntPtr) As 原生播放器结果

    Private ReadOnly 取空间Iamf呈现函数 As 取空间Iamf呈现原型 =
        解析可选导出(Of 取空间Iamf呈现原型)("FFF3FP_GetSpatialIamfPresentation")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设空间Iamf呈现原型(播放器 As IntPtr, 标识 As UInteger) As 原生播放器结果

    Private ReadOnly 设空间Iamf呈现函数 As 设空间Iamf呈现原型 =
        解析可选导出(Of 设空间Iamf呈现原型)("FFF3FP_SetSpatialIamfPresentation")

    Private ReadOnly 取扬声器校准数量函数 As 取扬声器校准数量原型 =
        解析可选导出(Of 取扬声器校准数量原型)("FFF3FP_GetSpatialSpeakerCalibrationCount")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 取扬声器校准原型(播放器 As IntPtr, 索引 As UInteger, 校准 As IntPtr) As 原生播放器结果

    Private ReadOnly 取扬声器校准函数 As 取扬声器校准原型 =
        解析可选导出(Of 取扬声器校准原型)("FFF3FP_GetSpatialSpeakerCalibration")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设扬声器校准原型(播放器 As IntPtr, 校准 As IntPtr) As 原生播放器结果

    Private ReadOnly 设扬声器校准函数 As 设扬声器校准原型 =
        解析可选导出(Of 设扬声器校准原型)("FFF3FP_SetSpatialSpeakerCalibration")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 重置扬声器校准原型(播放器 As IntPtr) As 原生播放器结果

    Private ReadOnly 重置扬声器校准函数 As 重置扬声器校准原型 =
        解析可选导出(Of 重置扬声器校准原型)("FFF3FP_ResetSpatialSpeakerCalibration")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设扬声器测试原型(播放器 As IntPtr, 扬声器 As UInteger,
        模式 As UInteger, 电平Db As Single, <MarshalAs(UnmanagedType.I1)> 启用 As Boolean) As 原生播放器结果

    Private ReadOnly 设扬声器测试函数 As 设扬声器测试原型 =
        解析可选导出(Of 设扬声器测试原型)("FFF3FP_SetSpatialTestSignal")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 取空间Iamf信息原型(播放器 As IntPtr, 信息 As IntPtr) As 原生播放器结果

    Private ReadOnly 取空间Iamf信息函数 As 取空间Iamf信息原型 =
        解析可选导出(Of 取空间Iamf信息原型)("FFF3FP_GetSpatialIamfInfo")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设空间Iamf归一化原型(播放器 As IntPtr, 目标Lkfs As Single) As 原生播放器结果

    Private ReadOnly 设空间Iamf归一化函数 As 设空间Iamf归一化原型 =
        解析可选导出(Of 设空间Iamf归一化原型)("FFF3FP_SetSpatialIamfNormalization")

    Friend ReadOnly Property 支持空间渲染配置 As Boolean
        Get
            Return 取空间渲染配置函数 IsNot Nothing AndAlso 设空间渲染配置函数 IsNot Nothing
        End Get
    End Property

    Friend ReadOnly Property 支持空间渲染电平 As Boolean
        Get
            Return 取空间渲染电平函数 IsNot Nothing AndAlso 重置空间渲染电平函数 IsNot Nothing
        End Get
    End Property

    Friend ReadOnly Property 支持空间Iamf信息 As Boolean
        Get
            Return 取空间Iamf信息函数 IsNot Nothing AndAlso 设空间Iamf归一化函数 IsNot Nothing
        End Get
    End Property

    Friend ReadOnly Property 支持空间元素监听 As Boolean
        Get
            Return 取空间元素电平数量函数 IsNot Nothing AndAlso 取空间元素电平函数 IsNot Nothing AndAlso
                设空间元素静音函数 IsNot Nothing AndAlso 设空间元素独奏函数 IsNot Nothing AndAlso
                清除空间元素独奏函数 IsNot Nothing
        End Get
    End Property

    Friend ReadOnly Property 支持空间响度电平 As Boolean
        Get
            Return 取空间响度电平函数 IsNot Nothing AndAlso 重置空间响度电平函数 IsNot Nothing
        End Get
    End Property

    Friend ReadOnly Property 支持空间元素响度 As Boolean
        Get
            Return 取空间元素响度函数 IsNot Nothing
        End Get
    End Property

    Friend ReadOnly Property 支持空间Iamf呈现 As Boolean
        Get
            Return 取空间Iamf呈现数量函数 IsNot Nothing AndAlso 取空间Iamf呈现函数 IsNot Nothing AndAlso
                设空间Iamf呈现函数 IsNot Nothing
        End Get
    End Property

    Friend ReadOnly Property 支持扬声器校准 As Boolean
        Get
            Return 取扬声器校准数量函数 IsNot Nothing AndAlso 取扬声器校准函数 IsNot Nothing AndAlso
                设扬声器校准函数 IsNot Nothing AndAlso 重置扬声器校准函数 IsNot Nothing AndAlso
                设扬声器测试函数 IsNot Nothing
        End Get
    End Property

    Friend Function 读取空间Iamf信息(播放器 As IntPtr, 信息 As IntPtr) As 原生播放器结果
        Dim 函数 = 取空间Iamf信息函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 信息)
    End Function

    Friend Function 设置空间Iamf归一化(播放器 As IntPtr, 目标Lkfs As Single) As 原生播放器结果
        Dim 函数 = 设空间Iamf归一化函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 目标Lkfs)
    End Function

    Friend Function 读取空间渲染配置(播放器 As IntPtr, 配置 As IntPtr) As 原生播放器结果
        Dim 函数 = 取空间渲染配置函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 配置)
    End Function

    Friend Function 写入空间渲染配置(播放器 As IntPtr, 配置 As IntPtr) As 原生播放器结果
        Dim 函数 = 设空间渲染配置函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 配置)
    End Function

    Friend Function 读取空间渲染能力(播放器 As IntPtr, 能力 As IntPtr) As 原生播放器结果
        Dim 函数 = 取空间渲染能力函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 能力)
    End Function

    Friend Function 读取空间渲染电平(播放器 As IntPtr, 电平 As IntPtr) As 原生播放器结果
        Dim 函数 = 取空间渲染电平函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 电平)
    End Function

    Friend Function 重置空间渲染电平(播放器 As IntPtr) As 原生播放器结果
        Dim 函数 = 重置空间渲染电平函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器)
    End Function

    Friend Function 读取空间元素电平数量(播放器 As IntPtr, ByRef 数量 As UInteger) As 原生播放器结果
        Dim 函数 = 取空间元素电平数量函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 数量)
    End Function

    Friend Function 读取空间元素电平(播放器 As IntPtr, 索引 As UInteger, 电平 As IntPtr) As 原生播放器结果
        Dim 函数 = 取空间元素电平函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 索引, 电平)
    End Function

    Friend Function 设置空间元素静音(播放器 As IntPtr, 标识 As UInteger, 静音 As Boolean) As 原生播放器结果
        Dim 函数 = 设空间元素静音函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 标识, If(静音, 1UI, 0UI))
    End Function

    Friend Function 设置空间元素独奏(播放器 As IntPtr, 标识 As UInteger, 独奏 As Boolean) As 原生播放器结果
        Dim 函数 = 设空间元素独奏函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 标识, If(独奏, 1UI, 0UI))
    End Function

    Friend Function 清除空间元素独奏(播放器 As IntPtr) As 原生播放器结果
        Dim 函数 = 清除空间元素独奏函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器)
    End Function

    Friend Function 读取空间响度电平(播放器 As IntPtr, 电平 As IntPtr) As 原生播放器结果
        Dim 函数 = 取空间响度电平函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 电平)
    End Function

    Friend Function 重置空间响度电平(播放器 As IntPtr) As 原生播放器结果
        Dim 函数 = 重置空间响度电平函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器)
    End Function

    Friend Function 读取空间元素响度(播放器 As IntPtr, 标识 As UInteger, 响度 As IntPtr) As 原生播放器结果
        Dim 函数 = 取空间元素响度函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 标识, 响度)
    End Function

    Friend Function 读取空间Iamf呈现数量(播放器 As IntPtr, ByRef 数量 As UInteger) As 原生播放器结果
        Dim 函数 = 取空间Iamf呈现数量函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 数量)
    End Function

    Friend Function 读取空间Iamf呈现(播放器 As IntPtr, 索引 As UInteger, 呈现 As IntPtr) As 原生播放器结果
        Dim 函数 = 取空间Iamf呈现函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 索引, 呈现)
    End Function

    Friend Function 选择空间Iamf呈现(播放器 As IntPtr, 标识 As UInteger) As 原生播放器结果
        Dim 函数 = 设空间Iamf呈现函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 标识)
    End Function

    Friend Function 读取扬声器校准数量(播放器 As IntPtr, ByRef 数量 As UInteger) As 原生播放器结果
        Dim 函数 = 取扬声器校准数量函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 数量)
    End Function

    Friend Function 读取扬声器校准(播放器 As IntPtr, 索引 As UInteger, 校准 As IntPtr) As 原生播放器结果
        Dim 函数 = 取扬声器校准函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 索引, 校准)
    End Function

    Friend Function 写入扬声器校准(播放器 As IntPtr, 校准 As IntPtr) As 原生播放器结果
        Dim 函数 = 设扬声器校准函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 校准)
    End Function

    Friend Function 重置扬声器校准(播放器 As IntPtr) As 原生播放器结果
        Dim 函数 = 重置扬声器校准函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器)
    End Function

    Friend Function 设置扬声器测试(播放器 As IntPtr, 扬声器 As UInteger,
        模式 As UInteger, 电平Db As Single, 启用 As Boolean) As 原生播放器结果
        Dim 函数 = 设扬声器测试函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 扬声器, 模式, 电平Db, 启用)
    End Function

    ''' <summary>按路径探测字幕流，返回顶层 JSON；无探测能力或调用失败返回 Nothing。</summary>
    Friend Function 探测字幕流JSON(本地路径 As String) As String
        If String.IsNullOrWhiteSpace(本地路径) Then Return Nothing
        Dim 函数 = 探测字幕流函数
        If 函数 Is Nothing Then Return Nothing
        Dim 路径指针 = IntPtr.Zero
        Dim 输出指针 = IntPtr.Zero
        Try
            路径指针 = Marshal.StringToCoTaskMemUTF8(本地路径)
            Dim 必需大小 As UInteger = 0
            Dim 首次 = 函数(路径指针, IntPtr.Zero, 0UI, 必需大小)
            If 首次 <> 原生播放器结果.成功 AndAlso 首次 <> 原生播放器结果.缓冲区不足 Then Return Nothing
            ' 内核契约保证至少返回终止 NUL（required >= 1）；对违反契约的返回
            ' 直接放弃，避免 AllocCoTaskMem 的未清零内存被当作字符串读越界
            ' （与 播放器会话.读取原生文本 的 required <= 1 守卫同形）。
            If 必需大小 <= 1UI Then Return Nothing
            输出指针 = Marshal.AllocCoTaskMem(CInt(必需大小))
            Dim 结果 = 函数(路径指针, 输出指针, 必需大小, 必需大小)
            If 结果 <> 原生播放器结果.成功 Then Return Nothing
            Return Marshal.PtrToStringUTF8(输出指针)
        Catch ex As Exception
            Return Nothing
        Finally
            If 输出指针 <> IntPtr.Zero Then Marshal.FreeCoTaskMem(输出指针)
            If 路径指针 <> IntPtr.Zero Then Marshal.FreeCoTaskMem(路径指针)
        End Try
    End Function


    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_GetApiVersion() As UInteger
    End Function
    ' ---- 动态元数据注入与帧边数据环（外部色彩变换 kind=3 通路） ----
    ' 这三个导出按"可选导出"动态解析（与字幕流探测同一模式）：旧内核没有它们时
    ' 能力属性答 False，整条通路按"内核不支持"静默降级。若改用静态 DllImport，
    ' 调用点会抛 EntryPointNotFoundException——"没有环"会变成启动崩溃。

    ' （帧/流边数据类型键与 FFF3FPDynamicMetadataPacket 镜像已随宿主泵删除：类型键
    '   属模块—内核的载荷语义，宿主不该持有字面值——语义完全由模块内部处理。）

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设置动态元数据原型(播放器 As IntPtr, 包数组 As IntPtr,
        数量 As UInteger) As 原生播放器结果

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 复制帧边数据原型(播放器 As IntPtr, 边数据类型 As UInteger,
        起始帧号 As Long, 缓冲区 As IntPtr, 容量 As UInteger,
        ByRef 写入大小 As UInteger, ByRef 找到帧号 As Long) As 原生播放器结果

    ' 注意：字段必须显式声明委托类型——VB 的字段声明不适用 Option 推断，
    ' 不写 As 的话字段类型是 Object，调用点走迟绑定，运行期抛
    ' MissingMemberException（泵每一拍都会中，且被泵的兜底 catch 吞成一行日志）。
    Private ReadOnly 设置动态元数据函数 As 设置动态元数据原型 =
        解析可选导出(Of 设置动态元数据原型)("FFF3FP_SetDynamicMetadata")
    Private ReadOnly 复制帧边数据函数 As 复制帧边数据原型 =
        解析可选导出(Of 复制帧边数据原型)("FFF3FP_CopyFrameSideDataAfter")

    ''' <summary>内核是否提供动态元数据注入导出。</summary>
    Friend ReadOnly Property 支持动态元数据注入 As Boolean
        Get
            Return 设置动态元数据函数 IsNot Nothing
        End Get
    End Property

    ''' <summary>内核是否提供帧边数据环导出。</summary>
    Friend ReadOnly Property 支持帧边数据环 As Boolean
        Get
            Return 复制帧边数据函数 IsNot Nothing
        End Get
    End Property

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 清除动态元数据原型(播放器 As 播放器原生句柄,
        类型 As UInteger) As 原生播放器结果

    Private ReadOnly 清除动态元数据函数 As 清除动态元数据原型 =
        解析可选导出(Of 清除动态元数据原型)("FFF3FP_ClearDynamicMetadata")

    Friend Sub 清除外部色彩变换(播放器 As 播放器原生句柄)
        ' FFF3FPDynamicMetadataKind.ExternalColorTransform。保留其他类型的注入。
        If 清除动态元数据函数 IsNot Nothing Then 清除动态元数据函数(播放器, 3UI)
    End Sub

    ' ---- ASR 音频 tap（可选导出，与字幕流探测同一动态解析模式） ----
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 启用音频Tap原型(播放器 As IntPtr, 配置 As IntPtr) As 原生播放器结果
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 停用音频Tap原型(播放器 As IntPtr) As 原生播放器结果
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 读音频Tap原型(播放器 As IntPtr, 目标 As IntPtr,
        容量 As UInteger, 块 As IntPtr) As 原生播放器结果
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 音频Tap统计原型(播放器 As IntPtr, 统计 As IntPtr) As 原生播放器结果

    Private ReadOnly 启用音频Tap函数 As 启用音频Tap原型 =
        解析可选导出(Of 启用音频Tap原型)("FFF3FP_EnableAudioTap")
    Private ReadOnly 停用音频Tap函数 As 停用音频Tap原型 =
        解析可选导出(Of 停用音频Tap原型)("FFF3FP_DisableAudioTap")
    Private ReadOnly 读音频Tap函数 As 读音频Tap原型 =
        解析可选导出(Of 读音频Tap原型)("FFF3FP_ReadAudioTap")
    Private ReadOnly 音频Tap统计函数 As 音频Tap统计原型 =
        解析可选导出(Of 音频Tap统计原型)("FFF3FP_GetAudioTapStats")

    ''' <summary>内核是否提供 ASR 音频 tap（旧内核缺席 → AI 字幕静默降级）。</summary>
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设置渲染后端原型(播放器 As 播放器原生句柄, 后端 As 播放器渲染引擎) As 原生播放器结果
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 读取渲染后端原型(播放器 As 播放器原生句柄, ByRef 后端 As 播放器渲染引擎) As 原生播放器结果
    Private ReadOnly 设置渲染后端函数 As 设置渲染后端原型 = 解析可选导出(Of 设置渲染后端原型)("FFF3FP_SetVideoRenderBackend")
    Private ReadOnly 读取渲染后端函数 As 读取渲染后端原型 = 解析可选导出(Of 读取渲染后端原型)("FFF3FP_GetVideoRenderBackend")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 读取字幕呈现原型(播放器 As 播放器原生句柄, ByRef 序号 As ULong, ByRef 计时 As Long) As 原生播放器结果
    Private ReadOnly 读取字幕呈现函数 As 读取字幕呈现原型 = 解析可选导出(Of 读取字幕呈现原型)("FFF3FP_GetSubtitlePresentation")

    Friend Function 读取字幕呈现(播放器 As 播放器原生句柄) As (序号 As ULong, 计时 As Long)
        Dim 序号 As ULong
        Dim 计时 As Long
        If 读取字幕呈现函数 Is Nothing OrElse 播放器 Is Nothing OrElse 播放器.IsInvalid OrElse 播放器.IsClosed OrElse
            读取字幕呈现函数(播放器, 序号, 计时) <> 原生播放器结果.成功 Then Return (0UL, 0L)
        Return (序号, 计时)
    End Function

    Friend ReadOnly Property 支持渲染后端 As Boolean
        Get
            Return 设置渲染后端函数 IsNot Nothing
        End Get
    End Property

    Friend Function 设置渲染后端(播放器 As 播放器原生句柄, 后端 As 播放器渲染引擎) As 原生播放器结果
        Return If(设置渲染后端函数 Is Nothing, 原生播放器结果.不支持, 设置渲染后端函数(播放器, 后端))
    End Function

    Friend Function 读取渲染后端(播放器 As 播放器原生句柄) As 播放器渲染引擎?
        Dim 后端 As 播放器渲染引擎
        If 读取渲染后端函数 Is Nothing OrElse 读取渲染后端函数(播放器, 后端) <> 原生播放器结果.成功 Then Return Nothing
        Return 后端
    End Function

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 读取Tap预读状态原型(播放器 As 播放器原生句柄, ByRef 正在预读 As UInteger) As 原生播放器结果
    Private ReadOnly 读取Tap预读状态函数 As 读取Tap预读状态原型 = 解析可选导出(Of 读取Tap预读状态原型)("FFF3FP_GetAudioTapReadAhead")

    Friend Function 正在预读音频Tap(播放器 As 播放器原生句柄) As Boolean
        Dim 正在预读 As UInteger
        Return 读取Tap预读状态函数 IsNot Nothing AndAlso 播放器 IsNot Nothing AndAlso
            Not 播放器.IsClosed AndAlso Not 播放器.IsInvalid AndAlso
            读取Tap预读状态函数(播放器, 正在预读) = 原生播放器结果.成功 AndAlso 正在预读 <> 0UI
    End Function

    Friend ReadOnly Property 支持音频Tap As Boolean
        Get
            Return 启用音频Tap函数 IsNot Nothing
        End Get
    End Property

    ''' <summary>安装 tap；环容量传 0 用默认（32 MiB）。已安装则重建（旧内容不保留）。</summary>
    Friend Function 启用音频Tap(播放器 As 播放器原生句柄, 环容量字节 As UInteger,
                           Optional 预读毫秒 As UInteger = 0UI) As 原生播放器结果
        Dim 函数 = 启用音频Tap函数
        If 函数 Is Nothing OrElse 播放器 Is Nothing OrElse 播放器.IsInvalid Then Return 原生播放器结果.不支持
        Dim 配置 As New 原生音频Tap配置 With {
            .大小 = CUInt(Marshal.SizeOf(Of 原生音频Tap配置)()),
            .版本 = 音频Tap版本,
            .环容量字节 = 环容量字节,
            .标志 = 预读毫秒
        }
        Dim 钉住 = GCHandle.Alloc(配置, GCHandleType.Pinned)
        Dim 已引用 As Boolean = False
        Try
            播放器.DangerousAddRef(已引用)
            Return 函数(播放器.DangerousGetHandle(), 钉住.AddrOfPinnedObject())
        Finally
            If 已引用 Then 播放器.DangerousRelease()
            钉住.Free()
        End Try
    End Function

    ''' <summary>卸载 tap 并释放环。未安装时也安全；此后读取报空环、统计报零。</summary>
    Friend Function 停用音频Tap(播放器 As 播放器原生句柄) As 原生播放器结果
        Dim 函数 = 停用音频Tap函数
        If 函数 Is Nothing OrElse 播放器 Is Nothing OrElse 播放器.IsInvalid Then Return 原生播放器结果.不支持
        Dim 已引用 As Boolean = False
        Try
            播放器.DangerousAddRef(已引用)
            Return 函数(播放器.DangerousGetHandle())
        Finally
            If 已引用 Then 播放器.DangerousRelease()
        End Try
    End Function

    ''' <summary>非阻塞取至多一块：元数据进 <paramref name="块"/>，PCM 进
    ''' <paramref name="缓冲区"/>（平面格式按 extended_data 逐平面排布）。空环答成功且
    ''' 已写字节数 = 0；容量不足答 <see cref="原生播放器结果.缓冲区不足"/>、块不消费。</summary>
    Friend Function 读音频Tap(播放器 As 播放器原生句柄, 缓冲区 As Byte(),
                              ByRef 块 As 原生音频Tap块) As 原生播放器结果
        Dim 函数 = 读音频Tap函数
        块 = New 原生音频Tap块 With {
            .大小 = CUInt(Marshal.SizeOf(Of 原生音频Tap块)()),
            .版本 = 音频Tap版本,
            .声道位置 = New Integer(音频Tap最大声道数 - 1) {}
        }
        If 函数 Is Nothing OrElse 播放器 Is Nothing OrElse 播放器.IsInvalid Then Return 原生播放器结果.不支持
        Dim 容量 As UInteger = 0UI
        Dim 缓冲钉住 As GCHandle = Nothing
        ' 块不能钉住：它含 Integer() 字段（ByValArray），是引用 ⇒ 非 blittable，
        ' GCHandle.Alloc(..., Pinned) 直接抛 "Object contains references"。
        ' 改走非托管内存 + StructureToPtr/PtrToStructure，由 marshaller 处理 ByValArray。
        Dim 块地址 As IntPtr = Marshal.AllocHGlobal(Marshal.SizeOf(Of 原生音频Tap块)())
        Dim 缓冲地址 As IntPtr = IntPtr.Zero
        Dim 已引用 As Boolean = False
        Try
            播放器.DangerousAddRef(已引用)
            Marshal.StructureToPtr(块, 块地址, False)
            If 缓冲区 IsNot Nothing Then
                容量 = CUInt(缓冲区.Length)
                缓冲钉住 = GCHandle.Alloc(缓冲区, GCHandleType.Pinned)
                缓冲地址 = 缓冲钉住.AddrOfPinnedObject()
            End If
            Dim 结果 = 函数(播放器.DangerousGetHandle(), 缓冲地址, 容量, 块地址)
            块 = Marshal.PtrToStructure(Of 原生音频Tap块)(块地址)
            Return 结果
        Finally
            If 已引用 Then 播放器.DangerousRelease()
            Marshal.FreeHGlobal(块地址)
            If 缓冲钉住.IsAllocated Then 缓冲钉住.Free()
        End Try
    End Function

    ''' <summary>tap 自安装起的单调计数（已丢块数非零 = 消费端跟不上，仅诊断）。</summary>
    Friend Function 取音频Tap统计(播放器 As 播放器原生句柄, ByRef 统计 As 原生音频Tap统计) As 原生播放器结果
        Dim 函数 = 音频Tap统计函数
        统计 = New 原生音频Tap统计 With {
            .大小 = CUInt(Marshal.SizeOf(Of 原生音频Tap统计)()),
            .版本 = 音频Tap版本
        }
        If 函数 Is Nothing OrElse 播放器 Is Nothing OrElse 播放器.IsInvalid Then Return 原生播放器结果.不支持
        Dim 钉住 = GCHandle.Alloc(统计, GCHandleType.Pinned)
        Dim 已引用 As Boolean = False
        Try
            播放器.DangerousAddRef(已引用)
            Dim 结果 = 函数(播放器.DangerousGetHandle(), 钉住.AddrOfPinnedObject())
            If 结果 = 原生播放器结果.成功 Then 统计 = DirectCast(钉住.Target, 原生音频Tap统计)
            Return 结果
        Finally
            If 已引用 Then 播放器.DangerousRelease()
            钉住.Free()
        End Try
    End Function

    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_Create(ByRef 配置 As 原生播放器配置, ByRef 播放器 As IntPtr) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_ConfigurePlaybackPerformance(播放器 As 播放器原生句柄,
        解码适配器索引 As Integer, 视频缓冲区策略 As UInteger, 音频缓冲区策略 As UInteger) As 原生播放器结果
    End Function


    ''' <summary>I/O 2.0 打开选项，逐字段对齐内核 FFF3FPIoOptions（32 字节，LayoutKind.Sequential）。
    ''' 字段类型/顺序不得调整：内核按 size/version 校验，缺字段或错位会被判 InvalidArgument。</summary>
    <StructLayout(LayoutKind.Sequential)>
    Friend Structure 原生IO选项
        ''' <summary>sizeof(FFF3FPIoOptions)，由宿主填实际字节数。</summary>
        Public 大小 As UInteger
        ''' <summary>结构版本，当前为 1。</summary>
        Public 版本 As UInteger
        ''' <summary>FFF3FPIoOptionsFlags 位掩码。</summary>
        Public 标志 As UInteger
        ''' <summary>空闲读取超时毫秒；0 = 由内核按测得 RTT 推导。</summary>
        Public 空闲读取超时Ms As UInteger
        ''' <summary>打开期限毫秒。</summary>
        Public 打开期限Ms As UInteger
        ''' <summary>定位期限毫秒。</summary>
        Public 定位期限Ms As UInteger
        ''' <summary>在途最大字节数；0 = 内核默认。</summary>
        Public 飞行最大字节数 As ULong
    End Structure

    Friend Const IO选项版本 As UInteger = 1UI
    ' 与内核 FFF3FPIoOptionsFlags 逐位对齐。
    Friend Const IO选项允许网络 As UInteger = 1UI << 0
    Friend Const IO选项正确性优先 As UInteger = 1UI << 1
    Friend Const IO选项允许重连 As UInteger = 1UI << 2
    Friend Const IO选项允许降级 As UInteger = 1UI << 3
    Friend Const IO选项允许RTSP_UDP回退 As UInteger = 1UI << 4
    ' FFF3FPIoRealtime：显式开启实时优先调度；不置位保持默认正确性优先。
    Friend Const IO选项实时优先 As UInteger = 1UI << 5
    ' FFF3FPIoDisableReconnect：显式关闭重连/重试；不置位保持默认重连。
    Friend Const IO选项禁用重连 As UInteger = 1UI << 6

    ' FFF3FP_OpenEx 是追加导出：与其它追加面同走动态解析，旧内核缺席时 支持打开扩展 = False，
    ' 宿主回退旧 FFF3FP_Open / FFF3FP_OpenNetwork，不在载入期抛 EntryPointNotFoundException。
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 打开扩展原型(播放器 As 播放器原生句柄, 路径UTF8 As IntPtr,
        ByRef 选项 As 原生IO选项) As 原生播放器结果

    Private ReadOnly 打开扩展函数 As 打开扩展原型 =
        解析可选导出(Of 打开扩展原型)("FFF3FP_OpenEx")

    ''' <summary>当前内核是否提供 I/O 2.0 的 FFF3FP_OpenEx（旧内核返回 False）。</summary>
    Friend ReadOnly Property 支持打开扩展 As Boolean
        Get
            Return 打开扩展函数 IsNot Nothing
        End Get
    End Property

    ''' <summary>经 OpenEx 打开；选项由调用方按本地/网络路径填好。内核缺席时返回 不支持。</summary>
    Friend Function 打开扩展(播放器 As 播放器原生句柄, 路径UTF8 As IntPtr,
        ByRef 选项 As 原生IO选项) As 原生播放器结果
        Dim 函数 = 打开扩展函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 路径UTF8, 选项)
    End Function

    ''' <summary>内核是否提供 FFF3FP_RequestAuxiliaryMetadata（追加导出，旧内核返回 False）。
    ''' 当前宿主没有调用方：仅完成互操作接线，待后续双流 UI/策略接入后再调用。</summary>
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 请求辅助元数据原型(播放器 As 播放器原生句柄, 启用 As UInteger) As 原生播放器结果

    Private ReadOnly 请求辅助元数据函数 As 请求辅助元数据原型 =
        解析可选导出(Of 请求辅助元数据原型)("FFF3FP_RequestAuxiliaryMetadata")

    Friend ReadOnly Property 支持辅助元数据 As Boolean
        Get
            Return 请求辅助元数据函数 IsNot Nothing
        End Get
    End Property

    ''' <summary>请求/关闭双流辅层元数据。当前无调用方；内核缺席时返回 不支持。</summary>
    Friend Function 请求辅助元数据(播放器 As 播放器原生句柄, 启用 As Boolean) As 原生播放器结果
        Dim 函数 = 请求辅助元数据函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, If(启用, 1UI, 0UI))
    End Function

    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_Open(播放器 As 播放器原生句柄, 路径UTF8 As IntPtr) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_OpenNetwork(播放器 As 播放器原生句柄, 路径UTF8 As IntPtr) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_Play(播放器 As 播放器原生句柄) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_Pause(播放器 As 播放器原生句柄) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_DiscardAudioOutput(播放器 As 播放器原生句柄) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_Stop(播放器 As 播放器原生句柄) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_Close(播放器 As 播放器原生句柄) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_Seek(播放器 As 播放器原生句柄, 位置100纳秒 As Long) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_SeekKeyframe(播放器 As 播放器原生句柄, 位置100纳秒 As Long) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_SeekFrame(播放器 As 播放器原生句柄, 帧序号 As Long) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_StepFrame(播放器 As 播放器原生句柄, 方向 As Integer) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_StepKeyframe(播放器 As 播放器原生句柄, 方向 As Integer) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_SelectVideoStream(播放器 As 播放器原生句柄, 流索引 As Integer) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_SelectAudioStream(播放器 As 播放器原生句柄, 流索引 As Integer) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_LoadExternalAudio(播放器 As 播放器原生句柄, 路径UTF8 As IntPtr, 流索引 As Integer, 偏移100纳秒 As Long) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_ClearExternalAudio(播放器 As 播放器原生句柄) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_SetExternalAudioOffset(播放器 As 播放器原生句柄, 偏移100纳秒 As Long) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_SetAudioDelay(播放器 As 播放器原生句柄, 延迟100纳秒 As Long) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_SetColorMode(播放器 As 播放器原生句柄, 模式 As UInteger, SDR峰值 As Single, HDR峰值 As Single, SDR纸白 As Single, 强制HDR输出 As UInteger) As 原生播放器结果
    End Function
    ' 呈现器实际按什么在配速（声明值/标定值/生效上限/是否锁上/没锁的原因/提交精度/屏幕停留对账）。
    ' 只有读、没有写：窗口翻帧上限是自动的 min(面板率, 视频率)，不是可调开关。
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_GetPresentPacingStatus(播放器 As 播放器原生句柄, ByRef 状态 As 原生呈现节律状态) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_SetOutputWindow(播放器 As 播放器原生句柄, 窗口 As IntPtr) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_SetInteractiveMove(播放器 As 播放器原生句柄, 启用 As UInteger) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_Set360View(播放器 As 播放器原生句柄, 启用 As UInteger,
                                      水平角度 As Single, 垂直角度 As Single,
                                      视场角 As Single) As 原生播放器结果
    End Function
    ' 截图帧回读：离屏渲染，不受遮挡/最小化影响，且能带 HDR/广色域的高精度帧。
    '
    ' ⚠ 同样必须动态解析（理由与下面的视图旋转一致）：这是"同版本号（16）内的新增导出"，
    '   静态导入会让未含该导出的内核抛 EntryPointNotFoundException。
    ' 两次调用契约：先传 像素=空 问尺寸（内核回"缓冲区不足"属正常），再按
    '   宽×高×每像素字节 分配后二调。布局固定取"源分辨率"，格式由请求的位深决定。
    Private Delegate Function 复制帧原型(播放器 As 播放器原生句柄, 像素 As IntPtr,
        容量 As UInteger, ByRef 宽 As UInteger, ByRef 高 As UInteger,
        布局 As UInteger, 格式 As UInteger) As 原生播放器结果

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 取末次帧位深原型(播放器 As 播放器原生句柄,
        ByRef 位深 As UInteger) As 原生播放器结果

    Private ReadOnly 复制帧函数 As 复制帧原型 = 解析可选导出(Of 复制帧原型)("FFF3FP_CopyFrame")
    Private ReadOnly 取末次帧位深函数 As 取末次帧位深原型 =
        解析可选导出(Of 取末次帧位深原型)("FFF3FP_GetLastCopyFrameBitDepth")

    ''' <summary>当前内核是否支持离屏帧回读（旧内核返回 False）。</summary>
    Friend ReadOnly Property 支持帧回读 As Boolean
        Get
            Return 复制帧函数 IsNot Nothing
        End Get
    End Property

    ''' <summary>问一次源分辨率帧尺寸（不取像素）。旧内核或无画面时返回 False。</summary>
    Friend Function 取帧尺寸(播放器 As 播放器原生句柄, ByRef 宽 As UInteger,
                             ByRef 高 As UInteger) As Boolean
        Dim 函数 = 复制帧函数
        If 函数 Is Nothing Then Return False
        Try
            ' 契约：像素为空指针时只回尺寸并返回"缓冲区不足"，这是正常路径不是错误。
            Dim 结果 = 函数(播放器, IntPtr.Zero, 0UI, 宽, 高, 0UI, 0UI)
            Return (结果 = 原生播放器结果.缓冲区不足 OrElse 结果 = 原生播放器结果.成功) AndAlso
                宽 > 0UI AndAlso 高 > 0UI
        Catch ex As Exception
            Return False
        End Try
    End Function

    ''' <summary>把源分辨率的一帧读进调用方缓冲。容量按字节计；16 位时每像素 8 字节。</summary>
    Friend Function 复制帧(播放器 As 播放器原生句柄, 缓冲 As IntPtr, 容量 As UInteger,
                           ByRef 宽 As UInteger, ByRef 高 As UInteger,
                           ByRef 位深 As UInteger) As Boolean
        Dim 函数 = 复制帧函数
        If 函数 Is Nothing Then Return False
        Try
            Dim 格式 = If(位深 = 16UI, 1UI, 0UI)
            Dim 结果 = 函数(播放器, 缓冲, 容量, 宽, 高, 0UI, 格式)
            If 结果 <> 原生播放器结果.成功 Then Return False
            Dim 实际位深 As UInteger = 0UI
            If 取末次帧位深函数 IsNot Nothing AndAlso
               取末次帧位深函数(播放器, 实际位深) = 原生播放器结果.成功 AndAlso 实际位深 > 0UI Then
                位深 = 实际位深
            End If
            Return True
        Catch ex As Exception
            Return False
        End Try
    End Function

    ' 视图旋转按顺时针四分之一圈计数（0..3），直接使用内核值。
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设置视图旋转原型(播放器 As 播放器原生句柄,
        四分一转 As UInteger) As 原生播放器结果

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 读取视图旋转原型(播放器 As 播放器原生句柄,
        ByRef 四分一转 As UInteger) As 原生播放器结果

    Private ReadOnly 设置视图旋转函数 As 设置视图旋转原型 = 解析可选导出(Of 设置视图旋转原型)("FFF3FP_SetViewRotation")
    Private ReadOnly 读取视图旋转函数 As 读取视图旋转原型 = 解析可选导出(Of 读取视图旋转原型)("FFF3FP_GetViewRotation")

    ''' <summary>当前内核是否支持视图旋转（旧内核返回 False）。</summary>
    Friend ReadOnly Property 支持视图旋转 As Boolean
        Get
            Return 设置视图旋转函数 IsNot Nothing
        End Get
    End Property

    ''' <summary>设置视图旋转（四分一转，顺时针 0..3）。内核不支持时返回 False。
    ''' 失败原因不在此层抛异常：与 探测字幕流JSON 同款——本模块只负责转发与
    ''' 能力探测，错误语义由 播放器会话 决定。</summary>
    Friend Function 设置视图旋转(播放器 As 播放器原生句柄, 四分一转 As UInteger) As Boolean
        Dim 函数 = 设置视图旋转函数
        If 函数 Is Nothing Then Return False
        Try
            Return 函数(播放器, 四分一转) = 原生播放器结果.成功
        Catch ex As Exception
            Return False
        End Try
    End Function

    ''' <summary>读取内核实际视图旋转，包含打开媒体时自动套用的源方向。</summary>
    Friend Function 读取视图旋转(播放器 As 播放器原生句柄, ByRef 四分一转 As UInteger) As Boolean
        四分一转 = 0UI
        Dim 函数 = 读取视图旋转函数
        If 函数 Is Nothing Then Return False
        Try
            Return 函数(播放器, 四分一转) = 原生播放器结果.成功 AndAlso 四分一转 <= 3UI
        Catch ex As Exception
            Return False
        End Try
    End Function

    ' RTX 视频超分辨率（VSR）：内核 FFF3FP_SetVideoSuperResolution / GetVideoSuperResolutionStatus。
    '
    ' ⚠ 与视图旋转同款，必须动态解析、不能静态导入：这两个导出同样是"同版本号内的新增"，
    '   而构造函数只校验版本号（仍是 20）。静态导入会让一个 20 版但**尚未含 VSR** 的内核在
    '   载入期就抛 EntryPointNotFoundException —— 那等于把"这台的内核没这能力"升级成
    '   "整个播放器起不来"。动态解析让它退化成"能力不可用"，由 UI 显示而不是崩溃。
    '
    ' 状态结构必须与内核 FFF3FPVideoSuperResolutionStatus 逐字段同宽同序：11 个 UInteger = 44 字节。
    ' 内核按 `size < sizeof || version <> PlayerApiVersion` 拒收（PlayerSession.cpp 的
    ' GetVideoSuperResolutionStatus），所以"同尺寸换顺序"是最危险的错法——它会过闸门并按错偏移读。
    <StructLayout(LayoutKind.Sequential)>
    Friend Structure 原生视频超分辨率状态
        Public 大小 As UInteger
        Public 版本 As UInteger
        Public 请求模式 As UInteger          ' 0 = Off，1 = Auto
        Public 是NVIDIA适配器 As UInteger
        Public 生效 As UInteger              ' 只表示驱动没拒绝本次请求，见 视频超分辨率状态文本
        Public 驱动拒绝闩 As UInteger
        Public 原因 As UInteger              ' 内核在 生效=1 时恒写 0(None)
        Public 源宽 As UInteger
        Public 源高 As UInteger
        Public 目标宽 As UInteger
        Public 目标高 As UInteger
    End Structure

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设置视频超分辨率原型(播放器 As 播放器原生句柄,
        模式 As UInteger) As 原生播放器结果

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 读取视频超分辨率状态原型(播放器 As 播放器原生句柄,
        ByRef 状态 As 原生视频超分辨率状态) As 原生播放器结果

    ' 与视图旋转同走 解析可选导出：句柄由模块持有，缓存下来的函数指针一直有效。
    Private ReadOnly 设置视频超分辨率函数 As 设置视频超分辨率原型 =
        解析可选导出(Of 设置视频超分辨率原型)("FFF3FP_SetVideoSuperResolution")
    Private ReadOnly 读取视频超分辨率状态函数 As 读取视频超分辨率状态原型 =
        解析可选导出(Of 读取视频超分辨率状态原型)("FFF3FP_GetVideoSuperResolutionStatus")

    ''' <summary>当前内核是否支持 RTX 视频超分辨率（旧内核返回 False）。
    ''' 两个入口都要在：只有 setter 没有状态读取的话，UI 就无从解释"为什么没生效"。</summary>
    Friend ReadOnly Property 支持视频超分辨率 As Boolean
        Get
            Return 设置视频超分辨率函数 IsNot Nothing AndAlso 读取视频超分辨率状态函数 IsNot Nothing
        End Get
    End Property

    ''' <summary>请求（True = Auto）或取消（False = Off）RTX 视频超分辨率。
    ''' 内核不支持时返回 False，不抛异常——能力探测与错误语义的分工同 设置视图旋转。
    ''' <para>再发一次 True 会清掉内核的"驱动拒绝"闩并重新探测，这是宿主唯一的复位路径，
    ''' 所以开关必须做成可来回切的，不能只做一次性开启。</para></summary>
    Friend Function 设置视频超分辨率(播放器 As 播放器原生句柄, 开启 As Boolean) As Boolean
        Dim 函数 = 设置视频超分辨率函数
        If 函数 Is Nothing Then Return False
        Try
            Return 函数(播放器, If(开启, 1UI, 0UI)) = 原生播放器结果.成功
        Catch ex As Exception
            Return False
        End Try
    End Function

    ''' <summary>读取 VSR 状态。调用前必须填好 大小 与 版本（与 FFF3FP_GetImageInfo 同规矩），
    ''' 版本用 播放器会话.期望API版本 这一处符号钉位，不在这里再抄一个字面量。</summary>
    Friend Function 读取视频超分辨率状态(播放器 As 播放器原生句柄,
        ByRef 状态 As 原生视频超分辨率状态) As Boolean
        Dim 函数 = 读取视频超分辨率状态函数
        If 函数 Is Nothing Then Return False
        Try
            Return 函数(播放器, 状态) = 原生播放器结果.成功
        Catch ex As Exception
            Return False
        End Try
    End Function

    ' NVIDIA 视频处理器私有流扩展自动 HDR（RTX TrueHDR）：内核
    ' FFF3FP_SetVideoAutoHdr / GetVideoAutoHdrStatus。与 VSR 同源同规矩——
    ' 同一个 ID3D11VideoProcessor 私有流扩展家族，只是换了一个 GUID
    ' （fdd62bb4-620b-4fd7-9ab3-1e59d0d544b3）与另一套载荷。
    '
    ' ⚠ 同样必须动态解析：这两个导出是"同版本号内的新增"，PlayerApiVersion 仍是 20。
    '   静态导入会让一个 20 版但**尚未含自动 HDR** 的内核在载入期抛
    '   EntryPointNotFoundException，把"这台内核没这能力"升级成"播放器起不来"。
    '
    ' 状态结构必须与内核 FFF3FPVideoAutoHdrStatus 逐字段同宽同序：11 个 UInteger = 44 字节。
    ' 内核按 `size < sizeof || version <> PlayerApiVersion` 拒收，所以"同尺寸换顺序"是最
    ' 危险的错法——它会过闸门并按错偏移读。字段顺序见 FFF.Player.Api.h:818-839。
    <StructLayout(LayoutKind.Sequential)>
    Friend Structure 原生视频自动HDR状态
        Public 大小 As UInteger
        Public 版本 As UInteger
        Public 请求模式 As UInteger          ' 0 = Off，1 = Auto
        Public 是NVIDIA适配器 As UInteger
        Public 生效 As UInteger              ' 探测读到 1 且最后一帧 Blt 成功；不等于画质有保证
        Public 驱动拒绝闩 As UInteger
        Public 原因 As UInteger              ' 内核在 生效=1 时恒写 0(None)
        Public 源宽 As UInteger
        Public 源高 As UInteger
        Public 输出宽 As UInteger
        Public 输出高 As UInteger
    End Structure

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设置视频自动HDR原型(播放器 As 播放器原生句柄,
        模式 As UInteger) As 原生播放器结果

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 读取视频自动HDR状态原型(播放器 As 播放器原生句柄,
        ByRef 状态 As 原生视频自动HDR状态) As 原生播放器结果

    ' 与 VSR 同走 解析可选导出：句柄由模块持有，缓存下来的函数指针一直有效。
    Private ReadOnly 设置视频自动HDR函数 As 设置视频自动HDR原型 =
        解析可选导出(Of 设置视频自动HDR原型)("FFF3FP_SetVideoAutoHdr")
    Private ReadOnly 读取视频自动HDR状态函数 As 读取视频自动HDR状态原型 =
        解析可选导出(Of 读取视频自动HDR状态原型)("FFF3FP_GetVideoAutoHdrStatus")

    ''' <summary>当前内核是否支持自动 HDR（旧内核返回 False）。
    ''' 两个入口都要在：只有 setter 没有状态读取的话，UI 就无从解释"为什么没生效"。</summary>
    Friend ReadOnly Property 支持视频自动HDR As Boolean
        Get
            Return 设置视频自动HDR函数 IsNot Nothing AndAlso 读取视频自动HDR状态函数 IsNot Nothing
        End Get
    End Property

    ''' <summary>请求（True = Auto）或取消（False = Off）自动 HDR。
    ''' 内核不支持时返回 False，不抛异常——能力探测与错误语义的分工同 设置视频超分辨率。
    ''' <para>再发一次 True 会清掉内核的"驱动拒绝"闩并重新探测，这是宿主唯一的复位路径，
    ''' 所以开关必须做成可来回切的，不能只做一次性开启。</para></summary>
    Friend Function 设置视频自动HDR(播放器 As 播放器原生句柄, 开启 As Boolean) As Boolean
        Dim 函数 = 设置视频自动HDR函数
        If 函数 Is Nothing Then Return False
        Try
            Return 函数(播放器, If(开启, 1UI, 0UI)) = 原生播放器结果.成功
        Catch ex As Exception
            Return False
        End Try
    End Function

    ''' <summary>读取自动 HDR 状态。调用前必须填好 大小 与 版本，
    ''' 版本用 播放器会话.期望API版本 这一处符号钉位。</summary>
    Friend Function 读取视频自动HDR状态(播放器 As 播放器原生句柄,
        ByRef 状态 As 原生视频自动HDR状态) As Boolean
        Dim 函数 = 读取视频自动HDR状态函数
        If 函数 Is Nothing Then Return False
        Try
            Return 函数(播放器, 状态) = 原生播放器结果.成功
        Catch ex As Exception
            Return False
        End Try
    End Function

    ' FFF3FP_SetGainMapEnabled。与自动 HDR / VSR 同源同规矩——
    ' PlayerApiVersion 不 bump，这是"同版本号内的追加导出"。
    ' ⚠ 必须动态解析：静态导入会让一个尚未含此符号的内核在载入期抛
    '   EntryPointNotFoundException，把"这台内核没这能力"升级成"播放器起不来"。
    '   缺失时 支持GainMap切换 = False，宿主隐藏按钮 / 切换返回 False，不抛。
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设置GainMap启用原型(播放器 As 播放器原生句柄,
        启用 As UInteger) As 原生播放器结果

    Private ReadOnly 设置GainMap启用函数 As 设置GainMap启用原型 =
        解析可选导出(Of 设置GainMap启用原型)("FFF3FP_SetGainMapEnabled")

    ''' <summary>当前内核是否导出了 GainMap 切换入口（旧内核返回 False，UI 据此降级）。</summary>
    Friend ReadOnly Property 支持GainMap切换 As Boolean
        Get
            Return 设置GainMap启用函数 IsNot Nothing
        End Get
    End Property

    ''' <summary>请求在 GainMap（已施加）与原始底图之间切换。
    ''' 内核不支持该导出、句柄无效、或返回非成功（非静图 / 无可用底图等）时返回 False，不抛。</summary>
    Friend Function 设置GainMap启用(播放器 As 播放器原生句柄, 启用 As Boolean) As Boolean
        Dim 函数 = 设置GainMap启用函数
        If 函数 Is Nothing Then Return False
        Try
            Return 函数(播放器, If(启用, 1UI, 0UI)) = 原生播放器结果.成功
        Catch ex As Exception
            Return False
        End Try
    End Function

    ' 可选辅层合成参数：内核 FFF3FP_SetAuxiliaryComposition。
    '
    ' ⚠ 同款动态解析：这是"同版本号（20）内的新增导出"，静态导入会让一个还不含它的
    '   20 版内核在载入期抛 EntryPointNotFoundException。缺失时 支持辅层合成 = False，
    '   调用方按"不请求合成"处理，其余通路逐位不变。
    '
    ' 结构必须与内核 FFF3FPAuxiliaryComposition 逐字段同宽同序：2×UInteger + Long +
    '   3×UInteger + Integer = 32 字节。版本门是内核自己的 1（FFF3FP_AUXILIARY_COMPOSITION_VERSION），
    '   不是 PlayerApiVersion —— 这一面按"同版本号内追加"演进，版本号归它自己所有。
    <StructLayout(LayoutKind.Sequential)>
    Friend Structure 原生辅层合成
        Public 大小 As UInteger
        Public 版本 As UInteger
        Public 帧序号 As Long
        Public 是否启用 As UInteger
        Public 残差中心 As UInteger
        Public 残差移位 As Integer
        Public 最大值 As UInteger
    End Structure

    Private Const 辅层合成版本 As UInteger = 1UI

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设置辅层合成原型(播放器 As 播放器原生句柄,
        ByRef 合成 As 原生辅层合成) As 原生播放器结果

    Private ReadOnly 设置辅层合成函数 As 设置辅层合成原型 =
        解析可选导出(Of 设置辅层合成原型)("FFF3FP_SetAuxiliaryComposition")

    ''' <summary>当前内核是否支持辅层合成（旧内核返回 False）。
    ''' 为 False 时宿主绝不请求合成，也绝不置"已预合成"标志。</summary>
    Friend ReadOnly Property 支持辅层合成 As Boolean
        Get
            Return 设置辅层合成函数 IsNot Nothing
        End Get
    End Property

    ''' <summary>把一帧的合成请求交给内核。参数由模块的合成面给出，宿主不解释。
    ''' 内核按帧号取"最后一条 ≤ 当前帧"，并在该帧未能配到辅层时扣下 kind=3 表。</summary>
    Friend Function 设置辅层合成(播放器 As 播放器原生句柄, 帧序号 As Long, 是否启用 As Boolean,
        残差中心 As UInteger, 残差移位 As Integer, 最大值 As UInteger) As Boolean
        Dim 函数 = 设置辅层合成函数
        If 函数 Is Nothing Then Return False
        Dim 请求 As New 原生辅层合成 With {
            .大小 = CUInt(Marshal.SizeOf(Of 原生辅层合成)()),
            .版本 = 辅层合成版本,
            .帧序号 = 帧序号,
            .是否启用 = If(是否启用, 1UI, 0UI),
            .残差中心 = 残差中心,
            .残差移位 = 残差移位,
            .最大值 = 最大值
        }
        Try
            Return 函数(播放器, 请求) = 原生播放器结果.成功
        Catch ex As Exception
            Return False
        End Try
    End Function

    ' 实际解码适配器读取：内核 FFF3FP_GetDecodeAdapterInfo（追加 ABI，见
    ' FFF.Native/3FP/Api/FFF.Player.DecodeAdapter.h）。
    '
    ' ⚠ 同款动态解析：这是"同版本号（20）内的追加导出"，静态导入会让一个还不含它的
    '   20 版内核在载入期抛 EntryPointNotFoundException。缺失时 支持解码适配器查询 = False，
    '   信息层退回只显示"GPU"，不显示显卡名。
    '
    ' 结构必须与内核 FFF3FPDecodeAdapterInfo 逐字段同宽同序：2×UInteger + Integer + UInteger
    '   = 16 字节。版本门是内核自己的 1（FFF3FP_DECODE_ADAPTER_VERSION），不是 PlayerApiVersion。
    <StructLayout(LayoutKind.Sequential)>
    Friend Structure 原生解码适配器信息
        Public 大小 As UInteger
        Public 版本 As UInteger
        ' DXGI EnumAdapters1 下标（与设置页 GPU 下拉同一索引空间）；-1 = 未知
        Public 适配器索引 As Integer
        ' 1 = 当前媒体正在用硬件解码；0 = 软解 / 没有视频
        Public 硬件解码 As UInteger
    End Structure

    Private Const 解码适配器版本 As UInteger = 1UI

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 读取解码适配器原型(播放器 As 播放器原生句柄,
        ByRef 信息 As 原生解码适配器信息) As 原生播放器结果

    Private ReadOnly 读取解码适配器函数 As 读取解码适配器原型 =
        解析可选导出(Of 读取解码适配器原型)("FFF3FP_GetDecodeAdapterInfo")

    ''' <summary>当前内核是否导出实际解码适配器读取（旧内核返回 False）。</summary>
    Friend ReadOnly Property 支持解码适配器查询 As Boolean
        Get
            Return 读取解码适配器函数 IsNot Nothing
        End Get
    End Property

    ''' <summary>读取内核当前实际解码所在的适配器。取不到（旧内核 / 句柄无效 / 调用失败）返回 Nothing。
    ''' 调用前由本方法填好 大小 与 版本，调用方不碰 ABI 头字段。</summary>
    Friend Function 读取解码适配器(播放器 As 播放器原生句柄) As 原生解码适配器信息?
        Dim 函数 = 读取解码适配器函数
        If 函数 Is Nothing OrElse 播放器 Is Nothing OrElse 播放器.IsInvalid OrElse 播放器.IsClosed Then Return Nothing
        Dim 信息 As New 原生解码适配器信息 With {
            .大小 = CUInt(Marshal.SizeOf(Of 原生解码适配器信息)()),
            .版本 = 解码适配器版本
        }
        Try
            If 函数(播放器, 信息) <> 原生播放器结果.成功 Then Return Nothing
            Return 信息
        Catch ex As Exception
            Return Nothing
        End Try
    End Function


    ' 呈现策略（VRR / G-SYNC / FreeSync 低时延路径）：内核 FFF3FP_SetPresentConfig。
    '
    ' ⚠ 与视图旋转/VSR 同款，必须动态解析：同版本号内的新增导出，静态导入会让一个
    '   20 版但**尚未含它**的内核在载入期抛 EntryPointNotFoundException —— 把"这台
    '   的内核没这能力"升级成"整个播放器起不来"。动态解析让其退化为能力不可用。
    '
    ' 语义是"偏好"不是"开关"：tearing present 只在渲染侧自适应降速（pace）真正介入时
    ' 兑现，健康播放对所有宿主保持 vblank 钳制；非 VRR 屏上交换链本就没带
    ' ALLOW_TEARING，请求自动落空。详见 FFF.Player.Api.h 的 SetPresentConfig 注释。
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设置呈现配置原型(播放器 As 播放器原生句柄,
        启用撕裂 As UInteger) As 原生播放器结果

    Private ReadOnly 设置呈现配置函数 As 设置呈现配置原型 =
        解析可选导出(Of 设置呈现配置原型)("FFF3FP_SetPresentConfig")

    ''' <summary>当前内核是否支持呈现策略切换（旧内核返回 False）。</summary>
    Friend ReadOnly Property 支持呈现配置 As Boolean
        Get
            Return 设置呈现配置函数 IsNot Nothing
        End Get
    End Property

    ''' <summary>请求 VRR 低时延呈现路径（True = 允许 tearing present）。
    ''' 旧内核返回 False，不抛异常——能力探测与错误语义的分工同 设置视图旋转。
    ''' <para>兑现条件在渲染侧：仅当自适应降速（pace）介入、呈现节律低于面板率时
    ''' 才真正走 tearing；其余情况保持 vblank 钳制，防非 VRR 屏可见撕裂。</para></summary>
    Friend Function 设置呈现配置(播放器 As 播放器原生句柄, 启用撕裂 As Boolean) As Boolean
        Dim 函数 = 设置呈现配置函数
        If 函数 Is Nothing Then Return False
        Try
            Return 函数(播放器, If(启用撕裂, 1UI, 0UI)) = 原生播放器结果.成功
        Catch ex As Exception
            Return False
        End Try
    End Function

    ' 显式 VRR（G-SYNC / FreeSync）策略：内核 FFF3FP_SetVrrConfig。
    '
    ' ⚠ 与 SetPresentConfig 同款，必须动态解析：同版本号内追加的导出，静态导入会让尚未
    '   含它的旧内核在载入期抛 EntryPointNotFoundException —— 把"这台内核没这能力"
    '   升级成"整个播放器起不来"。动态解析让其退化为能力不可用。
    '
    ' 已知限制：DXGI 没有可靠的"所接面板是否真为可变刷新率"查询，这里不做显示端 VRR
    ' 能力探测，也不在面板不支持时自动回退 Present(1,0)；固定刷新率面板上误开可见撕裂，
    ' 是否开启须由宿主/用户确认显示器处于 VRR 模式后决定。
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设置VRR配置原型(播放器 As 播放器原生句柄,
        启用VRR As UInteger) As 原生播放器结果

    Private ReadOnly 设置VRR配置函数 As 设置VRR配置原型 =
        解析可选导出(Of 设置VRR配置原型)("FFF3FP_SetVrrConfig")

    ''' <summary>当前内核是否提供显式 VRR 策略入口（旧内核返回 False）。</summary>
    Friend ReadOnly Property 支持VRR配置 As Boolean
        Get
            Return 设置VRR配置函数 IsNot Nothing
        End Get
    End Property

    ''' <summary>请求显式 VRR 低时延路径（True = 宿主/用户已确认显示器处于 VRR 模式）。
    ''' 旧内核导出缺失、句柄无效或调用失败一律返回 False，不抛异常——与 设置呈现配置 同分工。
    ''' <para>限制：不探测面板是否真为 VRR，也不做"面板不支持则回退 Present(1,0)"；
    ''' 固定刷新率面板误开会撕裂（DXGI 无可靠显示侧查询）。</para></summary>
    Friend Function 设置VRR配置(播放器 As 播放器原生句柄, 启用VRR As Boolean) As Boolean
        Dim 函数 = 设置VRR配置函数
        If 函数 Is Nothing Then Return False
        Try
            Return 函数(播放器, If(启用VRR, 1UI, 0UI)) = 原生播放器结果.成功
        Catch ex As Exception
            Return False
        End Try
    End Function

    ' 图片模式：缩放 + 平移。zoom=1 为适应窗口，pan 为相对未缩放画面的归一化偏移 [-1,1]。
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_SetViewTransform(播放器 As 播放器原生句柄,
                                            缩放 As Single, 水平平移 As Single,
                                            垂直平移 As Single) As 原生播放器结果
    End Function
    ' 光标锚定缩放：当前缩放 × 倍数，并保持锚点下的画面内容不动。
    ' 锚点按客户区归一化到 [0,1]，宿主直接传鼠标位置比例。
    ' 属**追加导出**：更早的内核没有该符号。这里刻意**不做静态导入** —— 静态导入会在
    ' 载入旧内核时直接抛 EntryPointNotFoundException，连视频播放都起不来。改为声明一个
    ' 委托并按需解析（见 取光标锚定缩放委托），缺失时返回 Nothing 由调用方回退。
    Friend Delegate Function 光标锚定缩放委托(播放器 As 播放器原生句柄,
                                              倍数 As Single, 锚点水平 As Single,
                                              锚点垂直 As Single,
                                              结果缩放指针 As IntPtr) As 原生播放器结果

    Private ReadOnly 光标锚定缩放函数 As 光标锚定缩放委托 =
        解析可选导出(Of 光标锚定缩放委托)("FFF3FP_ZoomViewAt")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 平移视图原型(播放器 As 播放器原生句柄,
        水平位移 As Single, 垂直位移 As Single) As 原生播放器结果

    Private ReadOnly 平移视图函数 As 平移视图原型 =
        解析可选导出(Of 平移视图原型)("FFF3FP_PanView")

    Friend Function 平移视图(播放器 As 播放器原生句柄, 水平位移 As Single, 垂直位移 As Single) As Boolean
        If 平移视图函数 Is Nothing Then Return False
        Return 平移视图函数(播放器, 水平位移, 垂直位移) = 原生播放器结果.成功
    End Function

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 读取图片缩放原型(播放器 As 播放器原生句柄,
        ByRef 当前倍率 As Single, ByRef 最小倍率 As Single, ByRef 最大倍率 As Single) As 原生播放器结果

    Private ReadOnly 读取图片缩放函数 As 读取图片缩放原型 =
        解析可选导出(Of 读取图片缩放原型)("FFF3FP_GetImageZoom")

    Friend Function 读取图片缩放(播放器 As 播放器原生句柄, ByRef 当前倍率 As Single,
                             ByRef 最小倍率 As Single, ByRef 最大倍率 As Single) As Boolean
        If 读取图片缩放函数 Is Nothing Then Return False
        Return 读取图片缩放函数(播放器, 当前倍率, 最小倍率, 最大倍率) = 原生播放器结果.成功
    End Function

    Friend Function 取光标锚定缩放委托() As 光标锚定缩放委托
        Return 光标锚定缩放函数
    End Function

    ' P0-2 呈现计数：追加导出，旧内核缺失时返回哨兵 ULong.MaxValue，
    ' 调用方据此退化为「每 tick 都下发」，不会把能力不可用升级成起不来。
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 读取呈现计数原型(播放器 As 播放器原生句柄,
        ByRef 计数 As ULong) As 原生播放器结果

    Private ReadOnly 读取呈现计数函数 As 读取呈现计数原型 =
        解析可选导出(Of 读取呈现计数原型)("FFF3FP_GetPresentationCounter")

    Friend Function 读取呈现计数(播放器 As 播放器原生句柄) As ULong
        Dim 函数 = 读取呈现计数函数
        If 函数 Is Nothing Then Return ULong.MaxValue
        Try
            Dim 计数 As ULong
            Return If(函数(播放器, 计数) = 原生播放器结果.成功, 计数, ULong.MaxValue)
        Catch ex As Exception
            Return ULong.MaxValue
        End Try
    End Function

    ' ---- 运行期前后预取计划（FFF.Player.Prefetch.h，可选导出） ----
    ' 内核新增面：旧内核没有这两个入口时 支持前后预取 = False，整条通路静默降级，
    ' 不影响任何播放。两个结构都是纯 POD，size/version 由调用方填好；快照布局与
    ' PlayerApiVersion(20)/SnapshotVersion(23) 都不动。
    ' reserved 用独立字段而不是 ByValArray，避开数组封送坑（与 原生图片信息 同款）。

    <StructLayout(LayoutKind.Sequential)>
    Friend Structure 前后预取计划
        Public 大小 As UInteger
        Public 版本 As UInteger
        Public 代次 As UInteger
        Public 标志 As UInteger
        ' UTF-8、vbLf 分隔的路径串：首项是当前媒体，其后是邻居（由近及远）。
        ' 空/Null 表示取消全部工作。用 IntPtr 让 x86/x64 指针宽度自动对齐。
        Public 路径表UTF8 As IntPtr
        Public 保留1 As UInteger
        Public 保留2 As UInteger
        Public 保留3 As UInteger
        Public 保留4 As UInteger
    End Structure

    <StructLayout(LayoutKind.Sequential)>
    Friend Structure 前后预取状态
        Public 大小 As UInteger
        Public 版本 As UInteger
        Public 已启用 As UInteger
        Public 档位 As UInteger
        Public 助手进程运行中 As UInteger
        Public 工作线程运行中 As UInteger
        Public 缓存静图帧数 As UInteger
        Public 缓存探测条目数 As UInteger
        Public 已缓存字节 As UInt64
        Public 预算字节 As UInt64
        Public 命中次数 As UInt64
        Public 未命中次数 As UInt64
        Public 已释放帧数 As UInt64
        Public 助手失败次数 As UInt64
        Public 保留1 As UInteger
        Public 保留2 As UInteger
        Public 保留3 As UInteger
        Public 保留4 As UInteger
        Public 保留5 As UInteger
        Public 保留6 As UInteger
        Public 保留7 As UInteger
        Public 保留8 As UInteger
    End Structure

    Private Const 前后预取计划版本 As UInteger = 1UI
    Private Const 前后预取状态版本 As UInteger = 1UI

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设置前后预取计划原型(ByRef 计划 As 前后预取计划) As 原生播放器结果

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 读取前后预取状态原型(ByRef 状态 As 前后预取状态) As 原生播放器结果

    Private ReadOnly 设置前后预取计划函数 As 设置前后预取计划原型 =
        解析可选导出(Of 设置前后预取计划原型)("FFF3FP_SetPrefetchPlan")
    Private ReadOnly 读取前后预取状态函数 As 读取前后预取状态原型 =
        解析可选导出(Of 读取前后预取状态原型)("FFF3FP_GetPrefetchStatus")

    ''' <summary>当前内核是否提供前后预取两个入口（旧内核返回 False，静默禁用）。</summary>
    Friend ReadOnly Property 支持前后预取 As Boolean
        Get
            Return 设置前后预取计划函数 IsNot Nothing AndAlso 读取前后预取状态函数 IsNot Nothing
        End Get
    End Property

    ''' <summary>下发前后预取计划。路径用 vbLf 拼成单个 UTF-8 串，首项是当前媒体。
    ''' 空列表下发空 plan（pathsUtf8 = IntPtr.Zero）取消当前代次全部工作；
    ''' 无导出或调用失败返回 False，不抛异常。</summary>
    Friend Function 设置前后预取计划(路径列表 As IReadOnlyList(Of String),
                                    代次 As UInteger, 标志 As UInteger) As Boolean
        Dim 函数 = 设置前后预取计划函数
        If 函数 Is Nothing Then Return False
        Dim 路径指针 As IntPtr = IntPtr.Zero
        Try
            Dim 计划 As New 前后预取计划 With {
                .大小 = CUInt(Marshal.SizeOf(Of 前后预取计划)()),
                .版本 = 前后预取计划版本,
                .代次 = 代次,
                .标志 = 标志
            }
            If 路径列表 IsNot Nothing AndAlso 路径列表.Count > 0 Then
                路径指针 = Marshal.StringToCoTaskMemUTF8(String.Join(vbLf, 路径列表))
                计划.路径表UTF8 = 路径指针
            Else
                计划.路径表UTF8 = IntPtr.Zero
            End If
            Return 函数(计划) = 原生播放器结果.成功
        Catch ex As Exception
            Return False
        Finally
            If 路径指针 <> IntPtr.Zero Then Marshal.FreeCoTaskMem(路径指针)
        End Try
    End Function

    ''' <summary>读取前后预取状态。调用前必须填好 大小 与 版本（与 FFF3FP_GetImageInfo 同规矩）。
    ''' 无导出或调用失败返回 Nothing。</summary>
    Friend Function 读取前后预取状态() As 前后预取状态?
        Dim 函数 = 读取前后预取状态函数
        If 函数 Is Nothing Then Return Nothing
        Try
            Dim 状态 As New 前后预取状态 With {
                .大小 = CUInt(Marshal.SizeOf(Of 前后预取状态)()),
                .版本 = 前后预取状态版本
            }
            If 函数(状态) <> 原生播放器结果.成功 Then Return Nothing
            Return 状态
        Catch ex As Exception
            Return Nothing
        End Try
    End Function

    ' ---- 启动期 CPU 放置（FFF.Player.CpuPlacement.h，可选导出） ----
    ' 默认关：宿主先在环境里看到 FFF_STARTUP_PLACEMENT=1 才肯碰这两个入口，否则调用
    ' 本身就会把 FFF.Native 提前加载，改变所有人的启动时序。旧内核没有导出 ⇒
    ' 支持启动期CPU放置 = False，整条通路静默不启用（不抬 API 版本、不动快照布局）。
    ' 放置是 CPU Sets 软亲和：Intel = P-core 组；AMD 多 CCD = UI 线程当前所在 L3 域。
    ' 正常由内核在首帧呈现时自己结束；没有媒体可放时宿主 3 s 兜底（见 Form1_Shown）。
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 启动期CPU放置开始原型() As Integer

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Sub 启动期CPU放置结束原型()

    Private ReadOnly 启动期CPU放置开始函数 As 启动期CPU放置开始原型 =
        解析可选导出(Of 启动期CPU放置开始原型)("FFF3FP_BeginStartupCpuPlacement")
    Private ReadOnly 启动期CPU放置结束函数 As 启动期CPU放置结束原型 =
        解析可选导出(Of 启动期CPU放置结束原型)("FFF3FP_EndStartupCpuPlacement")

    Friend ReadOnly Property 支持启动期CPU放置 As Boolean
        Get
            Return 启动期CPU放置开始函数 IsNot Nothing AndAlso 启动期CPU放置结束函数 IsNot Nothing
        End Get
    End Property

    ''' <summary>启用启动期 CPU 放置；返回内核是否真的写了进程默认 CPU 集合。</summary>
    Friend Function 启动期CPU放置开始() As Boolean
        Dim 函数 = 启动期CPU放置开始函数
        If 函数 Is Nothing Then Return False
        Try
            Return 函数() <> 0
        Catch
            Return False
        End Try
    End Function

    ''' <summary>结束启动期 CPU 放置（幂等；会话已接管进程默认集合时内核会自行保留）。</summary>
    Friend Sub 启动期CPU放置结束()
        Dim 函数 = 启动期CPU放置结束函数
        If 函数 Is Nothing Then Return
        Try
            函数()
        Catch
        End Try
    End Sub

    ' ---- CPU 策略诊断快照（FFF.Player.CpuPlacement.h，可选导出，P3-12） ----
    ' 内核追加 FFF3FP_GetCpuPlacementSnapshot：旧内核没有该入口时 支持CPU策略快照 = False，
    ' 整条通路静默降级，不影响任何播放。调用前由本文件自动填 大小/版本，与
    ' FFF3FP_GetImageInfo 同规矩（内核按 size/version 校验，字段少一个或类型不对会被判
    ' InvalidArgument）。字段顺序×类型与 C 头逐字节一致：22 × 4B = 88B，纯 POD。
    ' 属追加导出：不 bump PlayerApiVersion(20) / SnapshotVersion(23)，也不新增句柄生命周期语义。
    ' 保留1..保留4 用独立字段而不是 ByValArray（避开数组封送坑，与 前后预取计划 同款）。
    ' 计数/ID/class 取不到的用 0xFFFFFFFF 哨兵（内核 FFF3FP_CPUPLACEMENT_UNKNOWN），
    ' 消费方须按哨兵判「未知」而不是当成真值 0。

    <StructLayout(LayoutKind.Sequential)>
    Friend Structure 原生CPU策略快照
        ' 字段类型与顺序须与内核 FFF3FPCpuPlacementSnapshot 一致。
        Public 大小 As UInteger
        Public 版本 As UInteger
        ' 放置域：0=无 1=EfficiencyClass 2=CacheDomain；放置层级：0=无 1=首选 2=溢出 3=提升。
        Public 放置域 As UInteger
        Public 放置层级 As UInteger
        ' 位标志：AVAILABLE/DISABLED/FORCED/CLASS_RAISED/OVERLAY_PRIORITY/
        ' PRIORITY_SAVED/STARTUP_APPLIED/WORKER_PINNED，各占 1 位。
        Public 标志 As UInteger
        Public 进程优先级类 As Integer
        Public 基线优先级类 As Integer
        Public Tier0集合数 As UInteger
        Public Tier1集合数 As UInteger
        Public 进程默认集合数 As UInteger
        Public 首选域线程数 As UInteger
        Public 处理器组数 As UInteger
        Public Worker线程ID As UInteger
        Public Worker线程优先级 As Integer
        Public Worker显式集合数 As UInteger
        Public 呈现线程ID As UInteger
        Public 呈现线程显式集合数 As UInteger
        Public 解码线程数 As UInteger
        Public 保留1 As UInteger
        Public 保留2 As UInteger
        Public 保留3 As UInteger
        Public 保留4 As UInteger
    End Structure

    Private Const CPU策略快照版本 As UInteger = 1UI

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 读取CPU策略快照原型(播放器 As 播放器原生句柄,
        ByRef 快照 As 原生CPU策略快照) As 原生播放器结果

    Private ReadOnly 读取CPU策略快照函数 As 读取CPU策略快照原型 =
        解析可选导出(Of 读取CPU策略快照原型)("FFF3FP_GetCpuPlacementSnapshot")

    ''' <summary>当前内核是否提供 CPU 策略诊断快照（旧内核返回 False，静默降级）。</summary>
    Friend ReadOnly Property 支持CPU策略快照 As Boolean
        Get
            Return 读取CPU策略快照函数 IsNot Nothing
        End Get
    End Property

    ''' <summary>读取当前 CPU 策略诊断快照（放置域/层级/标志、tier0/tier1 集合数、进程
    ''' 优先级类与基线、worker 线程优先级、解码线程数、呈现线程是否已被钉）。
    ''' 调用前自动填 大小=Marshal.SizeOf、版本=1；无导出、句柄为空或调用失败返回 False，
    ''' 不抛异常。未知计数是 0xFFFFFFFF 哨兵，按「未知」处理即可。</summary>
    Friend Function 读取CPU策略快照(播放器 As 播放器原生句柄,
                                     ByRef 快照 As 原生CPU策略快照) As Boolean
        Dim 函数 = 读取CPU策略快照函数
        If 函数 Is Nothing Then Return False
        If 播放器 Is Nothing Then Return False
        Try
            快照 = New 原生CPU策略快照 With {
                .大小 = CUInt(Marshal.SizeOf(Of 原生CPU策略快照)()),
                .版本 = CPU策略快照版本
            }
            Return 函数(播放器, 快照) = 原生播放器结果.成功
        Catch ex As Exception
            Return False
        End Try
    End Function

    ' 视口封顶：非 0 时适配盒不超过源原生尺寸，于是"缩放"变成绝对的 屏幕:视频 像素比
    ' （缩放=1 即逐像素 1:1，窗口比源大时四周留黑边）。0 = 沿用"铺满窗口"的历史行为。
    ' 可选导出：旧内核没有这个入口时不能抛 EntryPointNotFoundException，调用方按能力位回退。
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Friend Delegate Function 设置原生尺寸封顶原型(播放器 As 播放器原生句柄,
                                                     开启 As UInteger) As 原生播放器结果

    Private ReadOnly 设置原生尺寸封顶函数 As 设置原生尺寸封顶原型 =
        解析可选导出(Of 设置原生尺寸封顶原型)("FFF3FP_SetFitLimitToNative")

    ''' <summary>当前内核是否提供视口封顶能力（旧内核返回 False）。</summary>
    Friend ReadOnly Property 支持原生尺寸封顶 As Boolean
        Get
            Return 设置原生尺寸封顶函数 IsNot Nothing
        End Get
    End Property

    ''' <summary>尝试设置视口封顶；旧内核缺失入口或调用失败时返回 False，不抛异常。</summary>
    Friend Function 尝试设置原生尺寸封顶(播放器 As 播放器原生句柄,
                                         开启 As Boolean) As Boolean
        Dim 函数 = 设置原生尺寸封顶函数
        If 函数 Is Nothing Then Return False
        Try
            Return 函数(播放器, If(开启, 1UI, 0UI)) = 原生播放器结果.成功
        Catch
            Return False
        End Try
    End Function
    ' 图片信息（帧数/动画/EXIF 旋转/格式位深/ICC/alpha/色彩原色）。调用前必须填好 大小 与 版本。
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_GetImageInfo(播放器 As 播放器原生句柄,
                                        ByRef 信息 As 原生图片信息) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_SetAudioEndpoint(播放器 As 播放器原生句柄, 端点UTF8 As IntPtr) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_SetAudioExclusiveMode(播放器 As 播放器原生句柄, 独占 As UInteger) As 原生播放器结果
    End Function

    ' 外部床渲染函数表转交：表由模块产出、宿主钉住后整张交出，内核在装载点拷贝一份，
    ' 所以调用返回即可解钉。传 IntPtr.Zero 表示撤下插槽、回到矩阵折叠。
    ' 附加导出：不抬 API 版本，也不动快照布局（见契约头）。
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_SetAudioRenderPlug(播放器 As 播放器原生句柄,
                                              表地址 As IntPtr) As 原生播放器结果
    End Function

    ' 插槽状态回读：生效=1 表示床由外部渲染器拥有，0 表示内核自己的矩阵折叠。
    ' 名称缓冲/两个计数都可给零——按契约它们是可选输出。
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_GetAudioRenderPlugState(播放器 As 播放器原生句柄,
                                                   ByRef 生效 As UInteger,
                                                   名称缓冲 As IntPtr, 名称容量 As UInteger,
                                                   ByRef 已渲染帧数 As ULong,
                                                   ByRef 已拒绝帧数 As ULong) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_SetPlaybackRate(播放器 As 播放器原生句柄, 速度 As Double) As 原生播放器结果
    End Function

    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_SetMonoAudio(播放器 As 播放器原生句柄, 启用 As UInteger) As 原生播放器结果
    End Function

    ' 双耳床渲染策略（附加导出：不抬 API 版本，不动快照布局）。
    ' 0=自动（按端点形态判定：3=耳机、5=头戴式） 1=强制双耳 2=强制立体声。
    ' 策略存在会话上，渲染器每次因设备切换重建都会重放它。
    '
    ' 这些导出一律动态解析：旧内核（版本 23 但晚于 SnapshotVersion 的首批提交）
    ' 可能根本没有符号。静态 DllImport 会在调用点抛 EntryPointNotFoundException，
    ' 而 安装音频直通插槽核心 的调用点没有本地捕获——异常会连带跳过同一 Try 块里
    ' 的模块注入泵启动。动态解析把「不支持」变成正常分支，并给出能力位。
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设置音频双耳策略原型(播放器 As 播放器原生句柄,
                                                 策略 As UInteger) As 原生播放器结果

    Private ReadOnly 设置音频双耳策略函数 As 设置音频双耳策略原型 =
        解析可选导出(Of 设置音频双耳策略原型)("FFF3FP_SetAudioBinauralPolicy")

    ' 策略回读：四个输出都可给零。形态是内核渲染器真正打开的那个端点的
    ' EndpointFormFactor 原值（0=属性存储没回答）；期望=策略与形态合起来是否
    ' 该把床双耳化；可用=插槽已装且端点是 2 声道（否则宿主应当隐藏控件）。
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 读取音频双耳状态原型(播放器 As 播放器原生句柄,
                                                  ByRef 策略 As UInteger,
                                                  ByRef 端点形态 As UInteger,
                                                  ByRef 期望双耳 As UInteger,
                                                  ByRef 可用 As UInteger) As 原生播放器结果

    Private ReadOnly 读取音频双耳状态函数 As 读取音频双耳状态原型 =
        解析可选导出(Of 读取音频双耳状态原型)("FFF3FP_GetAudioBinauralStatus")

    ' 音频源码直通三导出（附加导出：不抬 API 版本）。表由模块产出、宿主钉住后整张
    ' 交出，内核在装载点拷贝一份，调用返回即可解钉；IntPtr.Zero 表示撤下插槽、
    ' 整体回到解码路径。偏好模式：0=自动 1=强制 2=关。
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设置音频直通表原型(播放器 As 播放器原生句柄,
                                                  表地址 As IntPtr) As 原生播放器结果

    Private ReadOnly 设置音频直通表函数 As 设置音频直通表原型 =
        解析可选导出(Of 设置音频直通表原型)("FFF3FP_SetAudioPassthroughApi")

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设置音频响度原型(播放器 As 播放器原生句柄, 启用 As UInteger,
                                             目标响度 As Integer, 动态范围 As Integer) As 原生播放器结果

    Private ReadOnly 设置音频响度函数 As 设置音频响度原型 =
        解析可选导出(Of 设置音频响度原型)("FFF3FP_SetAudioLoudness")

    Friend ReadOnly Property 支持音频响度设置 As Boolean
        Get
            Return 设置音频响度函数 IsNot Nothing
        End Get
    End Property

    Friend Function FFF3FP_SetAudioLoudness(播放器 As 播放器原生句柄, 启用 As Boolean,
                                           目标响度 As Integer, 动态范围 As Integer) As 原生播放器结果
        If 设置音频响度函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 设置音频响度函数(播放器, If(启用, 1UI, 0UI), 目标响度, 动态范围)
    End Function

    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设置音频直通模式原型(播放器 As 播放器原生句柄,
                                                   模式 As UInteger) As 原生播放器结果

    Private ReadOnly 设置音频直通模式函数 As 设置音频直通模式原型 =
        解析可选导出(Of 设置音频直通模式原型)("FFF3FP_SetAudioPassthroughMode")

    ' 生效=1 表示直通通道拥有音轨；模式回读的是宿主偏好（不是快照里的生效路由）；
    ' 名称缓冲/编解码/突发计数都可给零——按契约它们是可选输出。
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 读取音频直通状态原型(播放器 As 播放器原生句柄,
                                                    ByRef 生效 As UInteger,
                                                    ByRef 模式 As UInteger,
                                                    ByRef 编解码 As UInteger,
                                                    名称缓冲 As IntPtr, 名称容量 As UInteger,
                                                    ByRef 突发数 As ULong) As 原生播放器结果

    Private ReadOnly 读取音频直通状态函数 As 读取音频直通状态原型 =
        解析可选导出(Of 读取音频直通状态原型)("FFF3FP_GetAudioPassthroughState")

    ''' <summary>当前内核是否同时提供双耳策略的写与读（旧内核返回 False）。</summary>
    Friend ReadOnly Property 支持双耳策略 As Boolean
        Get
            Return 设置音频双耳策略函数 IsNot Nothing AndAlso 读取音频双耳状态函数 IsNot Nothing
        End Get
    End Property

    ''' <summary>当前内核是否同时提供直通表、模式与状态回读（旧内核返回 False）。</summary>
    Friend ReadOnly Property 支持音频直通 As Boolean
        Get
            Return 设置音频直通表函数 IsNot Nothing AndAlso 设置音频直通模式函数 IsNot Nothing AndAlso
                   读取音频直通状态函数 IsNot Nothing
        End Get
    End Property

    Friend Function FFF3FP_SetAudioBinauralPolicy(播放器 As 播放器原生句柄,
                                                  策略 As UInteger) As 原生播放器结果
        Dim 函数 = 设置音频双耳策略函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 策略)
    End Function

    Friend Function FFF3FP_GetAudioBinauralStatus(播放器 As 播放器原生句柄,
                                                  ByRef 策略 As UInteger,
                                                  ByRef 端点形态 As UInteger,
                                                  ByRef 期望双耳 As UInteger,
                                                  ByRef 可用 As UInteger) As 原生播放器结果
        Dim 函数 = 读取音频双耳状态函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 策略, 端点形态, 期望双耳, 可用)
    End Function

    Friend Function FFF3FP_SetAudioPassthroughApi(播放器 As 播放器原生句柄,
                                                  表地址 As IntPtr) As 原生播放器结果
        Dim 函数 = 设置音频直通表函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 表地址)
    End Function

    Friend Function FFF3FP_SetAudioPassthroughMode(播放器 As 播放器原生句柄,
                                                   模式 As UInteger) As 原生播放器结果
        Dim 函数 = 设置音频直通模式函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 模式)
    End Function

    Friend Function FFF3FP_GetAudioPassthroughState(播放器 As 播放器原生句柄,
                                                    ByRef 生效 As UInteger,
                                                    ByRef 模式 As UInteger,
                                                    ByRef 编解码 As UInteger,
                                                    名称缓冲 As IntPtr, 名称容量 As UInteger,
                                                    ByRef 突发数 As ULong) As 原生播放器结果
        Dim 函数 = 读取音频直通状态函数
        If 函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 函数(播放器, 生效, 模式, 编解码, 名称缓冲, 名称容量, 突发数)
    End Function

    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_SetVolume(播放器 As 播放器原生句柄, 音量 As Single, 静音 As UInteger) As 原生播放器结果
    End Function

    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl)>
    Friend Function FFF3FP_SetTimedTextLayer(播放器 As 播放器原生句柄, ByRef 图层 As 原生定时文字图层) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_GetSnapshot(播放器 As 播放器原生句柄, ByRef 快照 As 原生播放器快照) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_ReadVideoPixel(播放器 As 播放器原生句柄, ByRef 探针 As 原生视频像素探针) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_GetAudioPeakLevels(播放器 As 播放器原生句柄, ByRef 峰值 As 原生音频峰值) As 原生播放器结果
    End Function

    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl)>
    Friend Function FFF3FP_GetTimedTextStatus(播放器 As 播放器原生句柄, ByRef 状态 As 原生定时文字状态) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl)>
    Friend Function FFF3FP_GetDanmakuStatus(播放器 As 播放器原生句柄, ByRef 状态 As 原生定时文字状态) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl)>
    Friend Function FFF3FP_GetLyricsStatus(播放器 As 播放器原生句柄, ByRef 状态 As 原生定时文字状态) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_MeasureTimedText(
        <MarshalAs(UnmanagedType.LPUTF8Str)> 文本UTF8 As String,
        <MarshalAs(UnmanagedType.LPUTF8Str)> 字体UTF8 As String,
        字号 As Single, 标志 As 原生定时文字标志, 最大宽度 As Single,
        描边宽度 As Single, 阴影X偏移 As Single, 阴影Y偏移 As Single,
        阴影有效 As UInteger, ByRef 测量 As 原生定时文字测量) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_MeasureTimedTextWidth(
        <MarshalAs(UnmanagedType.LPUTF8Str)> 文本UTF8 As String,
        <MarshalAs(UnmanagedType.LPUTF8Str)> 字体UTF8 As String,
        字号 As Single, 标志 As 原生定时文字标志, ByRef 宽度 As Single) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_GetMediaInfo(播放器 As 播放器原生句柄, 输出UTF8 As IntPtr, 输出大小 As UInteger, ByRef 所需大小 As UInteger) As 原生播放器结果
    End Function

    ' ICC 配置结构化报告（单行 JSON）。契约与 FFF3FP_GetMediaInfo 一致：
    ' 先以 IntPtr.Zero/0 探所需大小，再按返回的长度分配缓冲；无 ICC side-data 时
    ' 内核仍返回成功与 {"status":"absent"}，不是错误。
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_GetIccProfileInfo(播放器 As 播放器原生句柄, 输出UTF8 As IntPtr, 输出大小 As UInteger, ByRef 所需大小 As UInteger) As 原生播放器结果
    End Function

    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_GetDiscStatus(播放器 As 播放器原生句柄, 输出UTF8 As IntPtr, 输出大小 As UInteger, ByRef 所需大小 As UInteger) As 原生播放器结果
    End Function

    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_DiscNavigate(播放器 As 播放器原生句柄, 命令 As Integer, 参数 As Integer, Y As Integer) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_CopySdrFrame(播放器 As 播放器原生句柄, 像素 As IntPtr, 容量 As UInteger, ByRef 宽 As UInteger, ByRef 高 As UInteger, 仅光盘层 As UInteger) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_GetLastError(播放器 As 播放器原生句柄, 输出UTF8 As IntPtr, 输出大小 As UInteger, ByRef 所需大小 As UInteger) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Sub FFF3FP_Destroy(播放器 As IntPtr)
    End Sub
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_OpenBitmapSubtitle(路径UTF8 As IntPtr, 流索引 As Integer, ByRef 解码器 As IntPtr) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_ReadBitmapSubtitle(解码器 As 位图字幕原生句柄, ByRef 帧 As 原生位图字幕帧) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_CopyBitmapSubtitlePixels(解码器 As 位图字幕原生句柄, 输出 As IntPtr, 输出大小 As UInteger) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_SeekBitmapSubtitle(解码器 As 位图字幕原生句柄, 位置100纳秒 As Long) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_GetBitmapSubtitleLastError(解码器 As 位图字幕原生句柄, 输出UTF8 As IntPtr, 输出大小 As UInteger, ByRef 所需大小 As UInteger) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Sub FFF3FP_DestroyBitmapSubtitle(解码器 As IntPtr)
    End Sub
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_OpenAssSubtitle(路径UTF8 As IntPtr, 字体目录UTF8 As IntPtr,
                                            流索引 As Integer, ByRef 渲染器 As IntPtr) As 原生播放器结果
    End Function
    <UnmanagedFunctionPointer(CallingConvention.Cdecl)>
    Private Delegate Function 设置ASS替代字体原型(渲染器 As ASS字幕原生句柄,
        <MarshalAs(UnmanagedType.LPUTF8Str)> 字体 As String) As 原生播放器结果

    Private ReadOnly 设置ASS替代字体函数 As 设置ASS替代字体原型 =
        解析可选导出(Of 设置ASS替代字体原型)("FFF3FP_SetAssFallbackFont")

    Friend ReadOnly Property 支持ASS替代字体 As Boolean
        Get
            Return 设置ASS替代字体函数 IsNot Nothing
        End Get
    End Property

    Friend Function FFF3FP_SetAssFallbackFont(渲染器 As ASS字幕原生句柄, 字体 As String) As 原生播放器结果
        If 设置ASS替代字体函数 Is Nothing Then Return 原生播放器结果.不支持
        Return 设置ASS替代字体函数(渲染器, 字体)
    End Function

    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_RenderAssSubtitle(渲染器 As ASS字幕原生句柄, 位置100纳秒 As Long,
                                             画布宽度 As Integer, 画布高度 As Integer,
                                             ByRef 帧 As 原生位图字幕帧) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_CopyAssSubtitlePixels(渲染器 As ASS字幕原生句柄, 输出 As IntPtr,
                                                 输出大小 As UInteger) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Function FFF3FP_GetAssSubtitleLastError(渲染器 As ASS字幕原生句柄, 输出UTF8 As IntPtr,
                                                   输出大小 As UInteger, ByRef 所需大小 As UInteger) As 原生播放器结果
    End Function
    <DllImport(动态库名称, CallingConvention:=CallingConvention.Cdecl, ExactSpelling:=True)>
    Friend Sub FFF3FP_DestroyAssSubtitle(渲染器 As IntPtr)
    End Sub
End Module
