Imports System.IO
Imports System.Runtime.InteropServices
Imports System.Text
Imports System.Threading
Imports System.Threading.Tasks

Public Class Form1
    Private 光盘控制器 As 播放器光盘控制器
    Private Const WM_ENTERSIZEMOVE As Integer = &H231
    Private Const WM_EXITSIZEMOVE As Integer = &H232
    Private Const WM_APPCOMMAND As Integer = &H319
    Private Const DWMWA_CLOAK As Integer = 13
    Private Enum 多媒体操作
        下一项 = 11
        上一项 = 12
        停止 = 13
        播放暂停 = 14
        播放 = 46
        暂停 = 47
        快进 = 49
        快退 = 50
    End Enum
    Public Shared Property 当前主窗体 As Form1
    Private Const 跳转秒数 As Integer = 5
    Private Const HDR操作提示键 As String = "HDR模式"
    Private Shared ReadOnly 核心文件名称 As String() = {"FFF.Native.dll"}
    Private Shared ReadOnly FFmpeg核心文件前缀 As String() = {
        "avcodec",
        "avfilter",
        "avformat",
        "avutil",
        "swresample",
        "swscale"
    }
    ' 保留预载句柄，供内核稍后复用同一份模块。
    Private Shared ReadOnly 保留的核心文件句柄 As New List(Of IntPtr)

    Private 画面控件 As 播放器画面控件
    Private 播放控制器 As 播放器控制器
    ' 蓝牙端点/协议可能在播放中切换（耳机回连、A2DP 与 HFP 互换），500ms 复查一次默认端点；
    ' 只有补偿值变化才真正下发，空闲时只探测不 re-seek。
    Private 蓝牙延迟计时器 As LakeUI.PrecisionTimer
    ' 播放进度兜底：暂停/跳转/换片/停止/退出都有显式保存点，这个 15 秒计时器
    ' 只覆盖"一直在播、没有任何用户动作"的场景（异常退出最多丢 15 秒）。
    Private 播放进度计时器 As LakeUI.PrecisionTimer
    ' 系统媒体面板（SMTC）：首次真正打开音视频时才创建，冷启动不加载 WinRT 投影。
    ' 心跳独立于 15 秒进度计时器和 60 Hz 渲染泵，只在 正在播放 时以 1 Hz 推送时间轴。
    Private 系统媒体 As 系统媒体会话
    Private 系统媒体心跳 As LakeUI.PrecisionTimer
    Private 系统媒体卡已注册 As Boolean
    Private 系统媒体上次签名 As String = String.Empty
    Private 界面呈现器 As 播放器界面呈现器
    Private 窗口布局控制器 As 播放器窗口布局控制器
    Private 字幕图层呈现器 As 播放器字幕叠加呈现器
    Private 弹幕图层呈现器 As 播放器弹幕图层呈现器
    Private 歌词图层呈现器 As 播放器歌词呈现器
    Private 信息图层呈现器 As 播放器信息图层呈现器
    Private 剪辑区间控制器 As 播放器剪辑区间控制器
    Private 全屏交互控制器 As 播放器全屏交互控制器
    Private 流选择器 As 播放器流选择器
    Private 画面菜单控制器 As 播放器画面菜单控制器
    Private 视角360控制器 As 播放器360视角控制器
    Private 图片浏览控制器 As 播放器图片浏览控制器
    Private 视图旋转控制器 As 播放器视图旋转控制器
    Private 视频超分辨率控制器 As 播放器视频超分辨率控制器
    ' AI 实时字幕（docs/ai-subtitles/）：默认关；开启后由控制器自理 worker 生命周期。
    Private AI字幕控制器 As 播放器AI字幕控制器
    Private 视频自动HDR控制器 As 播放器视频自动HDR控制器
    Private 显示器唤醒 As 显示器唤醒请求
    Private 按钮图标 As 播放器按钮图标资源
    Private 任务栏缩略图 As 播放器任务栏缩略图
    Private 设置窗口 As Form设置
    Private 媒体信息窗口 As Form媒体信息
    Private 当前视频打开尺寸策略 As 视频打开尺寸策略?
    Private ReadOnly 播放列表数据 As New 播放列表 With {.播放模式 = 列表播放模式.顺序播放}
    Private 前后预取控制器 As 前后预取控制器
    Private 播放列表窗口 As Form播放列表
    Private 当前弹幕路径 As String = String.Empty
    Private 待打开外部文件 As String = String.Empty

    ' 【2026-11-06 图片/视频启动分流】图片/视频启动顺序不同：视频与音乐（含无文件启动）
    ' 遵循上游 30b2a7e 的 DWM Cloak 方案（Load 内同步 chrome+图层，首绘后开图，逐字不变）；
    ' 图片走画面优先（a8934a2 + 43a7f90）：chrome（Attach）与图层群延后到图片上屏之后。
    ' 在 Form1_Load 早期算定一次，Shown 只读它。只读不消费快照（取出仍归 Shown）。
    Private 本次启动图片优先 As Boolean

    Private 界面首绘已完成 As Boolean

    Private 待选中播放列表路径 As String = String.Empty
    Private 正在关闭 As Boolean
    Private 核心文件检查通过 As Boolean
    Private 核心文件错误说明 As String = String.Empty
    Private 正在显示HDR强制确认 As Boolean
    Private 已跳过HDR强制确认 As Boolean

    Private Event 方向键快捷键已请求 As KeyEventHandler

    <DllImport("dwmapi.dll")>
    Private Shared Function DwmSetWindowAttribute(hwnd As IntPtr, attribute As Integer,
                                                  ByRef value As Integer, size As Integer) As Integer
    End Function

    <DllImport("dwmapi.dll")>
    Private Shared Function DwmFlush() As Integer
    End Function

    Protected Overrides Sub OnHandleCreated(e As EventArgs)
        ' Cloak 保留逻辑可见性，让 LakeUI 的子窗口可以完成 GPU 首绘。
        If Not 界面首绘已完成 AndAlso Not DesignMode AndAlso
            ComponentModel.LicenseManager.UsageMode <> ComponentModel.LicenseUsageMode.Designtime Then
            Dim 隐藏 = 1
            Marshal.ThrowExceptionForHR(DwmSetWindowAttribute(Handle, DWMWA_CLOAK, 隐藏, 4))
        End If
        MyBase.OnHandleCreated(e)
    End Sub

    Protected Overrides Sub OnLoad(e As EventArgs)
        MyBase.OnLoad(e)
        ' 图标加载（.NET 11 WFO3000：运行时逻辑不得留在 InitializeComponent，移到此处）。
        ' 非单文件构建从 ICO.ico 加载；单文件发布不携带 sidecar，回退到 exe 内嵌图标的关联图标。
        Dim 图标路径 As String = IO.Path.Combine(AppContext.BaseDirectory, "ICO.ico")
        If IO.File.Exists(图标路径) Then
            Icon = New Icon(图标路径)
        Else
            Try
                Icon = System.Drawing.Icon.ExtractAssociatedIcon(Application.ExecutablePath)
            Catch
                ' 图标可缺席，不影响启动。
            End Try
        End If
    End Sub

    ''' <summary>
    ''' SMTC 的 GetForWindow 绑定的是当前 HWND；必须在句柄销毁前主动 ClearAll + IsEnabled=False，
    ''' 否则窗口关闭后系统面板可能保留一张无法控制的“幽灵卡片”。
    ''' </summary>
    Protected Overrides Sub OnFormClosing(e As FormClosingEventArgs)
        关闭系统媒体()
        MyBase.OnFormClosing(e)
    End Sub

    Private Shared Sub 同步绘制控件树(控件 As Control)
        If Not 控件.Visible OrElse 控件.IsDisposed Then Return
        控件.CreateControl()
        控件.Refresh()
        Dim GPU控件 = TryCast(控件, LakeUI.D3D_IGpuRenderable)
        If GPU控件 IsNot Nothing AndAlso 控件.ClientSize.Width > 0 AndAlso 控件.ClientSize.Height > 0 Then
            ' Cloak 后 WM_PAINT 可能被裁掉；通过 LakeUI 的同步桥接提交首帧。
            Using 图形 = 控件.CreateGraphics(),
                  绘制参数 As New PaintEventArgs(图形, 控件.ClientRectangle)
                LakeUI.D3D_PaintBridge.PaintRenderable(绘制参数, 控件, GPU控件)
            End Using
        End If
        For Each 子控件 As Control In 控件.Controls
            同步绘制控件树(子控件)
        Next
    End Sub

    Private Sub 完成界面首绘()
        If 正在关闭 OrElse 界面首绘已完成 Then Return
        PerformLayout()
        同步绘制控件树(Me)
        Marshal.ThrowExceptionForHR(DwmFlush())
        Dim 隐藏 = 0
        Marshal.ThrowExceptionForHR(DwmSetWindowAttribute(Handle, DWMWA_CLOAK, 隐藏, 4))
        界面首绘已完成 = True
    End Sub

    Protected Overrides Sub WndProc(ByRef m As Message)
        If m.Msg = WM_APPCOMMAND AndAlso 窗口当前有焦点() Then
            ' 系统媒体卡启用后，媒体键由 SMTC 的 ButtonPressed 统一接管。若这里继续处理，
            ' 同一次物理按键可能同时走 WM_APPCOMMAND、ProcessCmdKey、SMTC 三条路径，
            ' 播放/暂停会被切换两次，表现为“按一下没反应”。卡片关闭时保留旧路径。
            If 系统媒体卡已注册 Then
                m.Result = IntPtr.Zero
                Return
            End If
            Dim 命令 = CType((m.LParam.ToInt64() >> 16) And &HFFFL, 多媒体操作)
            If 处理多媒体命令(命令) Then
                m.Result = New IntPtr(1)
                Return
            End If
        End If
        ' 模态移动循环期间切换到低延迟呈现：窗口被系统搬运时 DWM 合成按节拍放行交换链帧，
        ' 拖动中的实时预览不保证每帧都被合成，Present(1,0) 会卡在等待帧同步/帧队列上，
        ' 视频画面因此停顿、拖完再一次性跳到新位置（同步丢失导致的跳帧）。
        ' SetInteractiveMove 让 Present 走 SyncInterval=0 的 tearing 路径并放宽帧率上限，
        ' 不等垂直同步直接提交每一张新画面；之前误判的秒级假死来自嵌套模态循环和
        ' LocationChanged 重绑（已分别由 PostMessage 与仅 SizeChanged 防抖解决），
        ' 与这条呈现路径无关。
        If m.Msg = WM_ENTERSIZEMOVE Then 播放控制器?.设置窗口移动状态(True)
        MyBase.WndProc(m)
        If m.Msg = WM_EXITSIZEMOVE Then 播放控制器?.设置窗口移动状态(False)
    End Sub

    ''' <summary>
    ''' 本次启动是否走「画面优先」（仅图片）。视频/音乐/无文件启动一律 False（上游现行）。
    ''' 判据只能用扩展名：此刻内核还没 probe，媒体信息.是静态图片 尚不可得。扩展名这一侧
    ''' 与图片模式共用同一张表（播放列表.是图片文件），预判口径与开图后的真实判定一致。
    ''' 快照为空（不带文件启动）没有"先看图"诉求 ⇒ 上游现行方案。
    ''' </summary>
    Private Function 判定本次启动图片优先() As Boolean
        Dim 预览文件 = If(String.IsNullOrEmpty(待打开外部文件),
                          My.Application.待处理启动文件快照(), 待打开外部文件)
        If String.IsNullOrEmpty(预览文件) Then Return False
        Return 播放列表.是图片文件(预览文件)
    End Function

    Private Sub Form1_Load(sender As Object, e As EventArgs) Handles MyBase.Load
        当前主窗体 = Me
        ' LakeUI 设备创建与 UI 首次使用必须串行，避免预热线程竞争。
        Try
            My.MyApplication.GPU预热线程?.Join()
        Catch
        End Try
        LakeUI.GlobalOptions.GlobalTextQuality = LakeUI.GlobalOptions.TextQualityMode.Outline
        LakeUI.MessageDialogOptions.BackdropEnabled = True
        LakeUI.MessageDialogOptions.BackdropMode = LakeUI.PopupBackdropMode.Auto
        LakeUI.MessageDialogOptions.BackdropTintColor = Color.FromArgb(120, 0, 0, 0)
        LakeUI.MessageDialogOptions.BackdropBlurRadius = 30
        LakeUI.MessageDialogOptions.BackdropBlurPasses = 2
        LakeUI.FloatingToolTipForm.BackdropEnabled = True
        LakeUI.FloatingToolTipForm.BackdropMode = LakeUI.PopupBackdropMode.Auto
        LakeUI.FloatingToolTipForm.BackdropTintColor = Color.FromArgb(120, 0, 0, 0)
        LakeUI.FloatingToolTipForm.BackdropBlurRadius = 30
        LakeUI.FloatingToolTipForm.BackdropBlurPasses = 2
        ' 【2026-11-06 图片/视频启动分流】图片启动时 chrome（Attach）延后到图片上屏之后
        ' （Shown 的消息队列里排在开图之后）。依据 a8934a2：图片渲染走画面控件的子窗口
        ' 句柄，一丁点都不依赖 chrome；Attach 实测 440.2 ms（其中 SetWindowPos
        ' (SWP_FRAMECHANGED) 258.5 ms 是固有成本），挡在开图前就是纯等待。
        ' 视频/音乐/无文件启动保持上游顺序：Load 内同步 Attach（30b2a7e DWM Cloak 方案）。
        ' 视频画面与底部工具栏必须随窗口边框实时布局。LakeUI 的尺寸移动优化会在模态
        ' 移动/缩放循环内冻结客户区坐标，拖边框缩放或从最大化拖回时视频与工具栏仍按
        ' 旧窗口尺寸绘制并被新窗口裁切，画面看起来像损坏/错位。
        ThisIsYourWindow1.SizeMoveRefreshOptimization = False
        本次启动图片优先 = 判定本次启动图片优先()
        If Not 本次启动图片优先 Then
            ThisIsYourWindow1.Attach(Me)
        End If
        KeyPreview = True
        MinimumSize = New Size(875, 500)
        更新弹幕按钮可见性()
        SP加载器.启动时加载()
        设置.启动时加载设置()
        文件关联管理器.启动后台同步(文件关联选项.从设置(设置.实例对象))
        字体控制.更新所有控件字体属性()
        设置.应用SP个性化设置()
        设置.加载SP自定义图标()
        AddHandler 播放列表数据.列表变化, AddressOf 播放列表数据_列表变化

        Dim 核心解析错误 = 尝试初始化核心和播放器()
        If Not String.IsNullOrEmpty(核心解析错误) Then 核心文件错误说明 = 核心解析错误
    End Sub

    ''' <summary>解析并注入 FFmpeg 核心目录；成功时继续完成播放器主体初始化并返回空串。</summary>
    Private Function 尝试初始化核心和播放器() As String
        核心文件检查通过 = False
        ' FFmpeg 核心解析必须在任何 FFF.Native 调用之前完成：手动目录经独立探针做全格式能力检测，
        ' 未手动指定时按 同目录 → 系统环境变量 PATH 自动解析，之后把唯一目录注入原生 delay-load。
        Dim 核心解析错误 = 准备FFmpeg核心目录()
        If Not String.IsNullOrEmpty(核心解析错误) Then Return 核心解析错误

        Dim 缺失文件 = 核心文件名称.Where(Function(文件名) Not 可以加载核心文件(文件名)).
            Concat(FFmpeg核心文件前缀.
                Where(Function(前缀) Not 可以加载核心文件(前缀)).
                Select(Function(前缀) $"{前缀}.dll 或 {前缀}-数字.dll")).
            ToArray()
        If 缺失文件.Length > 0 Then
            Return String.Join(vbCrLf, {
                "以下播放器核心文件缺失或无法加载：",
                String.Join("、", 缺失文件),
                "请在弹出的 FFmpeg 核心页中选择包含完整核心文件的目录，或恢复自动后重新启动。"})
        End If

        按钮图标 = 播放器按钮图标资源.加载()
        配置播放器按钮图标()

        画面控件 = New 播放器画面控件 With {.Dock = DockStyle.Fill}
        MP_DX视频容器.Controls.Add(画面控件)
        AddHandler 画面控件.文件拖入, AddressOf 画面控件_文件拖入

        播放控制器 = New 播放器控制器(
            Function() 画面控件.输出窗口句柄, SynchronizationContext.Current,
            CType(设置.实例对象.解码方式, 解码模式))
        前后预取控制器 = New 前后预取控制器(播放列表数据, Function() 播放控制器.当前媒体路径)
        启动蓝牙延迟计时器()
        启动播放进度计时器()
        显示器唤醒 = New 显示器唤醒请求()
        播放控制器.设置SDR峰值亮度(设置.实例对象.HDR映射SDR参考亮度)
        播放控制器.设置HDR峰值亮度(设置.实例对象.HDR峰值亮度)
        剪辑区间控制器 = New 播放器剪辑区间控制器(播放控制器, 画面控件,
            MB_剪辑区间模式, MP_剪辑区间操作容器, P_剪辑区间进度条容器,
            P_剪辑区间按钮容器, MB_传给3FUI)
        流选择器 = New 播放器流选择器(Me, MP_DX视频容器, MCM_流选择器, 播放控制器)
        流选择器.应用全局字体(设置.实例对象.字体)
        界面呈现器 = 创建界面呈现器()
        界面呈现器.设置音量百分比(设置.实例对象.音量百分比)
        播放控制器.设置音量(CSng(设置.实例对象.音量百分比 / 100.0F))
        ' AI 实时字幕：必须在字幕图层呈现器之前建 —— 呈现器要拿它的「取当前条目」
        ' 委托当绘制扩展。worker 起停／菜单开关／媒体切换重装 tap 全在控制器里，
        ' Form1 只保留这一处传参和一个事件订阅（失败静默，绝不影响既有字幕）。
        ' 控制器只建对象、不开线程，代价可忽略。
        AI字幕控制器 = New 播放器AI字幕控制器(
            Function() 播放控制器.取当前句柄(),
            Function() 播放控制器.安全读取媒体信息(),
            AddressOf 安全显示操作信息,  ' 封送包装：worker 结果线程也会调它，裸调即跨线程写 UI
            Sub(值) 设置.实例对象.Ai字幕已停用 = 值,
            AddressOf 打开Ai字幕设置,
            AddressOf 同步AI字幕派生状态)
        ' 字幕来源是一个四选一：关 / 内嵌 / 外挂 / AI 实时。两条互斥边都从这里接上：
        ' 选择 AI 时清掉普通字幕；手动选择普通字幕成功后停用 AI。
        播放控制器.AI字幕 = AI字幕控制器
        AI字幕控制器.清除普通字幕 = AddressOf 播放控制器.切换到AI字幕
        ' 启动时读取扩展包，按上次的选择恢复 AI 字幕。
        AI字幕控制器.应用设置()
        AddHandler 播放控制器.媒体已打开, AddressOf AI字幕控制器.媒体已打开

        AddHandler 画面控件.Ctrl滚轮, AddressOf 画面控件_Ctrl滚轮
        窗口布局控制器 = New 播放器窗口布局控制器(Me, MP_DX视频容器, 画面控件,
            AddressOf 播放控制器.重绑输出窗口,
            AddressOf 播放控制器.尝试设置原生尺寸封顶,
            Not 本次启动图片优先)
        窗口布局控制器.设置内容尺寸模式(设置.实例对象.内容原始尺寸模式)
        画面菜单控制器 = New 播放器画面菜单控制器(
            Me, 画面控件, MCM_标题栏菜单, MCM_调整渲染区域大小, MCM_截取当前画面,
            窗口布局控制器, AddressOf 播放控制器.安全读取快照,
            Function() 设置.实例对象.取得初始画面尺寸(),
            Function() 播放控制器.当前媒体路径,
            Sub(文本) 信息图层呈现器?.显示操作信息(文本, &HFF69DF8BUI),
            Function() 播放控制器.读取原始帧(),
            AddressOf 播放控制器.保存原始帧为Jxl并读取同帧Png,
            AddressOf 播放控制器.设置播放速度,
            Function() 播放控制器.当前视图旋转,
            AddressOf 播放控制器.安全读取媒体信息)
        视角360控制器 = New 播放器360视角控制器(
            Me, 画面控件, MCM_标题栏菜单,
            Sub(启用, 水平角度, 垂直角度, 视场角)
                播放控制器.设置360视角(启用, 水平角度, 垂直角度, 视场角)
            End Sub,
            Sub(文本) 信息图层呈现器?.显示操作信息(文本, &HFF69DF8BUI, "360°视频"))
        图片浏览控制器 = New 播放器图片浏览控制器(
            画面控件,
            Sub(缩放, 水平平移, 垂直平移)
                播放控制器.设置视图变换(缩放, 水平平移, 垂直平移)
            End Sub,
            Sub(方向) 播放相邻项目(方向),
            Sub(文本) 信息图层呈现器?.显示操作信息(文本, &HFF69DF8BUI, "图片"),
            AddressOf 图片光标锚定缩放,
            AddressOf 播放控制器.平移视图,
            Function() 播放控制器.当前视图旋转,
            AddressOf 播放控制器.读取图片缩放,
            Function() 播放控制器.读取呈现计数)
        ' 图片模式通过 Handled 接管左右方向键，用于切换图片。
        AddHandler 方向键快捷键已请求, AddressOf 图片浏览控制器.处理方向键快捷键
        AddHandler 图片浏览控制器.图片模式已变化, AddressOf 图片浏览控制器_图片模式已变化
        ' 内核在打开媒体时按源方向转正，控制器管理手动旋转及自动转正偏好。
        视图旋转控制器 = New 播放器视图旋转控制器(
            MCM_视图旋转,
            Sub(四分一转) 播放控制器.设置视图旋转(四分一转),
            Function() 播放控制器.当前视图旋转,
            Sub(文本) 信息图层呈现器?.显示操作信息(文本, &HFF69DF8BUI, "旋转"),
            设置.实例对象.自动转正,
            Sub(值) 设置.实例对象.自动转正 = 值,
            Sub(值) 窗口布局控制器?.更新内容旋转(值))
        AddHandler 播放控制器.媒体已打开, AddressOf 视图旋转控制器.媒体已打开
        ' RTX 视频超分辨率：内核逐帧判定，宿主只负责"请求/取消"与把原因摊开。
        ' 媒体打开后重放偏好是必需的——VSR 请求是会话内状态，新会话从内核默认的 Off 起步。
        ' 入口已移到 设置 → 视频超分辨率 页（10-18），标题栏菜单不再挂它，避免两处开关。
        视频超分辨率控制器 = New 播放器视频超分辨率控制器(
            Sub(开启) 播放控制器.设置视频超分辨率(开启),
            Function() 播放控制器.视频超分辨率状态文本(),
            Function() 播放控制器.支持视频超分辨率,
            Sub(文本) 信息图层呈现器?.显示操作信息(文本, &HFF69DF8BUI, "超分辨率"),
            设置.实例对象.RTX视频超分辨率,
            Sub(值) 设置.实例对象.RTX视频超分辨率 = 值)
        AddHandler 播放控制器.媒体已打开, AddressOf 视频超分辨率控制器.媒体已打开
        ' NVIDIA 视频处理器私有流扩展自动 HDR（TrueHDR）：同样会话内状态、同样逐帧判定。
        ' 与 VSR 的入口同页并列，但概念、载荷、GUID 都不同，各自的开关互不代理。
        ' compare 模式由内核强制互斥（返回 InvalidState），宿主不尝试绕过。
        视频自动HDR控制器 = New 播放器视频自动HDR控制器(
            Sub(开启) 播放控制器.设置视频自动HDR(开启),
            Function() 播放控制器.视频自动HDR状态文本(),
            Function() 播放控制器.支持视频自动HDR,
            Sub(文本) 信息图层呈现器?.显示操作信息(文本, &HFF69DF8BUI, "自动 HDR"),
            设置.实例对象.NVIDIA自动HDR,
            Sub(值) 设置.实例对象.NVIDIA自动HDR = 值)
        AddHandler 播放控制器.媒体已打开, AddressOf 视频自动HDR控制器.媒体已打开
        画面菜单控制器.应用全局字体(设置.实例对象.字体)
        光盘控制器 = New 播放器光盘控制器(Me, 画面控件, 播放控制器, MCM_标题栏菜单)
        全屏交互控制器 = New 播放器全屏交互控制器(Me, 画面控件,
            ModernPanel1, MP_剪辑区间操作容器, Function() 剪辑区间控制器.模式已启用)

        AddHandler ThisIsYourWindow1.FullScreenChanged, AddressOf ThisIsYourWindow1_FullScreenChanged
        AddHandler 播放控制器.状态已变化, AddressOf 播放控制器_状态已变化
        AddHandler 播放控制器.媒体已打开, AddressOf 播放控制器_媒体已打开
        AddHandler 播放控制器.首帧呈现, AddressOf 播放控制器_首帧呈现
        AddHandler 播放控制器.媒体已打开, AddressOf 播放控制器_媒体已打开_前后预取
        AddHandler 播放控制器.播放结束, AddressOf 播放控制器_播放结束
        AddHandler 播放控制器.播放速度已变化, AddressOf 播放控制器_播放速度已变化
        AddHandler 播放控制器.媒体已打开, AddressOf 剪辑区间控制器.媒体已打开
        AddHandler 播放控制器.播放错误, AddressOf 播放控制器_播放错误
        AddHandler 播放控制器.操作提示, AddressOf 播放控制器_操作提示
        AddHandler 播放控制器.跳转落点已确认, AddressOf 播放控制器_跳转落点已确认
        AddHandler 播放控制器.HDR输出状态已确认, AddressOf 播放控制器_HDR输出状态已确认
        AddHandler 播放控制器.外部字幕已加载, AddressOf 播放控制器_外部字幕已加载
        AddHandler 播放控制器.字幕选择已变化, AddressOf 播放控制器_字幕选择已变化
        AddHandler 播放控制器.外部弹幕已加载, AddressOf 播放控制器_外部弹幕已加载
        AddHandler 播放控制器.外部歌词已加载, AddressOf 播放控制器_外部歌词已加载
        AddHandler 界面呈现器.请求跳转到关键帧, AddressOf 界面呈现器_请求跳转到关键帧
        AddHandler 界面呈现器.请求跳转到位置, AddressOf 界面呈现器_请求跳转到位置
        AddHandler 界面呈现器.音量已变更, AddressOf 界面呈现器_音量已变更
        AddHandler 界面呈现器.播放状态已刷新, AddressOf 剪辑区间控制器.播放状态已刷新
        ' 双耳策略的"跟随设备"就靠这条 100 ms 心跳：内核在默认端点变化后自己会重建
        ' 渲染器并重读端点形态，这里再把"形态还适不适用"折算一次下发。不另开
        ' 通知线程，也不给内核加设备回调。
        AddHandler 界面呈现器.播放状态已刷新, AddressOf 播放控制器_同步双耳策略
        AddHandler 界面呈现器.播放状态已刷新, AddressOf 界面呈现器_播放状态已刷新
        AddHandler 剪辑区间控制器.模式已变化, AddressOf 剪辑区间控制器_模式已变化
        AddHandler MB_剪辑区间模式.Click, AddressOf 剪辑区间控制器.切换模式
        AddHandler P_剪辑区间按钮容器.SizeChanged, AddressOf 剪辑区间控制器.按钮容器大小已变化
        AddHandler 剪辑区间控制器.进度条.请求跳转, AddressOf 剪辑区间控制器.进度条请求跳转
        AddHandler MB_后退到关键帧.Click, AddressOf 剪辑区间控制器.后退到关键帧
        AddHandler MB_前进到关键帧.Click, AddressOf 剪辑区间控制器.前进到关键帧
        AddHandler MB_后退一帧.Click, AddressOf 剪辑区间控制器.后退一帧
        AddHandler MB_进一帧.Click, AddressOf 剪辑区间控制器.前进一帧
        AddHandler MB_设为入点.Click, AddressOf 剪辑区间控制器.设为入点
        AddHandler MB_设为出点.Click, AddressOf 剪辑区间控制器.设为出点
        AddHandler MB_去入点.Click, AddressOf 剪辑区间控制器.去入点
        AddHandler MB_去出点.Click, AddressOf 剪辑区间控制器.去出点
        AddHandler MB_传给3FUI.Click, AddressOf 剪辑区间控制器.传给3FUI
        AddHandler MB_停止.Click, AddressOf 剪辑区间控制器.停止已点击
        AddHandler 方向键快捷键已请求, AddressOf 剪辑区间控制器.处理方向键快捷键
        界面呈现器.启动()
        更新弹幕按钮状态()
        ' 【2026-11-06 图片/视频启动分流】图片启动时四个图层呈现器（字幕/弹幕/歌词/信息）
        ' 的构造延后到图片上屏之后（Shown 的消息队列里排在开图之后）。依据 43a7f90：
        ' 它们实测吃掉 24_streamsel_done→25_layers_done 段 177.5 ms，且各自 ctor 内
        ' Start 60 Hz 计时器（三条泵 = 6 条线程）；外部引用点全部带 ?./IsNot Nothing 守卫，
        ' 晚建不会 NPE。视频/音乐/无文件启动保持上游顺序：Load 内同步构造（30b2a7e）。
        ' 图片路径下这次 应用初始画面尺寸 按无 chrome 口径计算（Attach 已延后），
        ' 与 a8934a2 图片优先启动完全一致；chrome 接管后的几何微调由 Shown 队列自然完成。
        If Not 本次启动图片优先 Then
            创建图层呈现器()
        End If
        ' 内容原始尺寸模式在打开媒体后才决定窗口；启动阶段保留设计器默认尺寸，
        ' 避免先按 854×480 落位再被媒体事件改一次。
        ' "最大化窗口"模式的置顶动作放在 Shown（chrome Attach 之后），Load 里设的
        ' WindowState 会被接管边界重置。
        If Not 设置.实例对象.启动窗口最大化 AndAlso Not 设置.实例对象.内容原始尺寸模式 Then
            窗口布局控制器.应用初始画面尺寸(设置.实例对象.取得初始画面尺寸())
        End If
        PerformLayout()
        核心文件检查通过 = True
        Return ""
    End Function

    ''' <summary>任务栏缩略图底部按钮：上一个、播放/暂停、下一个。失败不影响播放器启动。</summary>
    Private Sub 初始化任务栏缩略图()
        If 正在关闭 OrElse IsDisposed OrElse 任务栏缩略图 IsNot Nothing OrElse
           按钮图标 Is Nothing OrElse 播放控制器 Is Nothing OrElse 界面呈现器 Is Nothing Then Return
        Try
            任务栏缩略图 = New 播放器任务栏缩略图(
                Me, 按钮图标,
                AddressOf 播放控制器.切换播放暂停,
                Sub() 播放相邻项目(-1),
                Sub() 播放相邻项目(1))
            任务栏缩略图.更新播放状态(界面呈现器.当前播放状态)
        Catch ex As Exception
            任务栏缩略图?.Dispose()
            任务栏缩略图 = Nothing
            System.Diagnostics.Debug.WriteLine("初始化任务栏缩略图按钮失败：" & ex.Message)
        End Try
    End Sub

    Private Sub 界面呈现器_播放状态已刷新(sender As Object, e As EventArgs)
        If 正在关闭 OrElse 界面呈现器 Is Nothing Then Return
        任务栏缩略图?.更新播放状态(界面呈现器.当前播放状态)
    End Sub

    Private Function 准备FFmpeg核心目录() As String
        FFmpeg核心管理.当前启动目录 = ""
        FFmpeg核心管理.当前启动手动 = False
        Try
            Dim 解析 = FFmpeg核心管理.解析启动核心()
            If 解析.手动 AndAlso 解析.检测 IsNot Nothing AndAlso String.IsNullOrEmpty(解析.错误) Then
                Dim 旧记录 = 设置.实例对象.FFmpeg手动核心检测记录
                If Not ReferenceEquals(旧记录, 解析.检测) Then
                    设置.实例对象.FFmpeg手动核心检测记录 = 解析.检测
                    设置.退出时保存设置()
                End If
            End If
            If Not String.IsNullOrEmpty(解析.错误) OrElse String.IsNullOrEmpty(解析.目录) Then
                Return If(String.IsNullOrEmpty(解析.错误), "未能解析到可用的 FFmpeg 核心目录。", 解析.错误)
            End If
            If Not 播放器原生接口.设置运行时目录(解析.目录) Then
                Return "无法把 FFmpeg 核心目录注入内核：" & 解析.目录 &
                    "（内核可能已提前加载 FFmpeg，或缺少目录注入导出）。"
            End If
            FFmpeg核心管理.当前启动目录 = 解析.目录
            FFmpeg核心管理.当前启动手动 = 解析.手动
            Return ""
        Catch ex As Exception
            Return "解析 FFmpeg 核心目录失败：" & ex.Message
        End Try
    End Function

    Private Shared Function 可以加载核心文件(文件名 As String) As Boolean
        If FFmpeg核心文件前缀.Any(Function(前缀) String.Equals(前缀, 文件名, StringComparison.OrdinalIgnoreCase)) Then
            Dim 解析目录 = FFmpeg核心管理.当前启动目录
            If String.IsNullOrWhiteSpace(解析目录) Then Return False
            For Each 候选路径 In FFmpeg核心管理.枚举核心文件(解析目录, 文件名)
                If 尝试加载核心文件(候选路径) Then Return True
            Next
            Return False
        End If

        Return 尝试加载核心文件(文件名)
    End Function

    ' 裸名 TryLoad 命中后的实际路径解析（C-LDR-PATH-VALIDATE@1）：LoadLibrary 默认搜索序
    ' 与 .NET NuGet 探测实际命中的文件，凭传入的名字无法定位，须向句柄问路。仅本文件使用。
    <DllImport("kernel32.dll", CharSet:=CharSet.Unicode)>
    Private Shared Function GetModuleFileNameW(hModule As IntPtr, 缓冲 As StringBuilder, 长度 As Integer) As UInteger
    End Function

    Private Shared Function 尝试加载核心文件(文件名 As String) As Boolean
        Dim 句柄 = IntPtr.Zero
        Try
            If Path.IsPathFullyQualified(文件名) Then
                If Not NativeLibrary.TryLoad(文件名, 句柄) Then Return False
            ElseIf Not NativeLibrary.TryLoad(文件名, GetType(Form1).Assembly, Nothing, 句柄) Then
                Return False
            End If
            ' 内核稍后用 delay-load 打开同一模块（FfmpegRuntime.cpp:65-112）。保留句柄 = 只加引用计数，
            ' 省掉开窗段把整条 FFmpeg 闭包再映射一遍（实测 ~15-35 ms）。
            ' 但内核只搜「FFF.Native 所在目录 → exe 目录」，从不搜 PATH：裸名 TryLoad 走
            ' LoadLibrary 默认搜索序 + NuGet 探测，实际命中路径可能不在该序内——凭名字
            ' 推断不了同址，必须用 GetModuleFileNameW 向句柄问实际命中路径再做目录校验；
            ' 命中路径不属于内核搜索序时 Free 释放（含解析失败），让内核按自己的搜索序
            ' 重新解析，否则会把内核根本不用的模块钉死在进程里。
            Try
                Dim 判定路径 = 文件名
                If Not Path.IsPathFullyQualified(文件名) Then
                    Dim 缓冲 As New StringBuilder(1024)
                    If GetModuleFileNameW(句柄, 缓冲, 缓冲.Capacity) = 0UI Then
                        判定路径 = String.Empty
                    Else
                        判定路径 = 缓冲.ToString()
                    End If
                End If
                If 属于内核搜索目录(判定路径) Then
                    保留的核心文件句柄.Add(句柄)
                Else
                    NativeLibrary.Free(句柄)
                End If
            Catch ex As Exception
                ' TryLoad 成功后的决策段兜底：句柄不得以「既未保留也未释放」漏出（R4-a）。
                If 句柄 <> IntPtr.Zero Then NativeLibrary.Free(句柄)
                Return False
            End Try
            Return True
        Catch ex As BadImageFormatException
            Return False
        Catch ex As DllNotFoundException
            Return False
        End Try
    End Function

    ' 宿主只接受落在本次启动解析目录（或程序自身目录）中的 FFmpeg 核心文件，
    ' 保证六个 DLL 均来自同一个核心目录，不跨目录混拼。
    Private Shared Function 属于内核搜索目录(文件名 As String) As Boolean
        If Not Path.IsPathFullyQualified(文件名) Then Return False
        Dim 目录 = Path.GetDirectoryName(Path.GetFullPath(文件名))
        If String.IsNullOrEmpty(目录) Then Return False
        Dim 目标目录 = {AppContext.BaseDirectory,
            Path.GetDirectoryName(GetType(Form1).Assembly.Location),
            FFmpeg核心管理.当前启动目录}
        Return 目标目录.Any(Function(候选) Not String.IsNullOrEmpty(候选) AndAlso
            String.Equals(目录.TrimEnd("\"c, "/"c), 候选.TrimEnd("\"c, "/"c), StringComparison.OrdinalIgnoreCase))
    End Function

    Private Shared Iterator Function 枚举可加载核心文件(前缀 As String) As IEnumerable(Of String)
        Dim 解析目录 = FFmpeg核心管理.当前启动目录
        If String.IsNullOrWhiteSpace(解析目录) Then Return
        For Each 候选路径 In FFmpeg核心管理.枚举核心文件(解析目录, 前缀)
            Yield 候选路径
        Next
    End Function

    Private Function 创建界面呈现器() As 播放器界面呈现器
        Return New 播放器界面呈现器(
            ETB_媒体进度条, ETB_音量条, MB_播放和暂停,
            按钮图标.取得(播放器按钮图标.播放), 按钮图标.取得(播放器按钮图标.暂停),
            MB_软件解码或硬件解码, MB_HDR模式, MB_GainMap切换,
            MB_当前视频编码显示, MB_当前音频编码显示, MB_当前声道数显示, MB_双耳模式, HCL_时间戳显示, Panel4,
            JEC_HDR选项前面的空白占位, JEC_GainMap切换前面的空白占位, JEC_当前视频编码显示前面的空白占位,
            JEC_当前音频编码显示前面的空白占位, JEC_当前声道数显示前面的空白占位,
            JEC_双耳模式前面的空白占位, 画面控件,
            AddressOf 播放控制器.安全读取快照,
            AddressOf 播放控制器.读取双耳状态,
            Function() 播放控制器.是否正在切换,
            Function() 播放控制器.解码器,
            Function() 播放控制器.GainMap已启用,
            AddressOf 播放控制器.读取色彩变换内容描述)
    End Function

    Private Sub 配置播放器按钮图标()
        按钮图标.应用(MB_播放和暂停, 播放器按钮图标.播放)
        按钮图标.应用(MB_停止, 播放器按钮图标.停止)
        按钮图标.应用(MB_倒退或上一个, 播放器按钮图标.倒退或上一个)
        按钮图标.应用(MB_快进或下一个, 播放器按钮图标.前进或下一个)
        按钮图标.应用(MB_打开文件, 播放器按钮图标.打开)
        按钮图标.应用(MB_软件设置, 播放器按钮图标.设置)
        按钮图标.应用(MB_播放列表, 播放器按钮图标.播放列表)
        按钮图标.应用(MB_剪辑区间模式, 播放器按钮图标.剪辑区间)
        按钮图标.应用(MB_查看当前媒体信息, 播放器按钮图标.元数据)
        按钮图标.应用(MB_选择流, 播放器按钮图标.流选择)
    End Sub

    Private Sub 创建图层呈现器()
        ' 关闭之后不再创建图层及其计时器。
        If 正在关闭 OrElse 字幕图层呈现器 IsNot Nothing Then
            Return
        End If
        字幕图层呈现器 = New 播放器字幕叠加呈现器(画面控件,
            AddressOf 播放控制器.安全读取快照, Function() 播放控制器.当前字幕,
            AddressOf 播放控制器.提交定时文字图层,
            AddressOf AI字幕控制器.取当前条目,
            Function() 播放器原生接口.读取字幕呈现(播放控制器.取当前句柄()))
        ' 纯音频（无视频轨）原本不驱动字幕图层，AI 字幕就永远上不了屏。装了有效包才
        ' 打开这条回退路径：没装包时呈现器行为与从前完全一致。
        字幕图层呈现器.AI字幕已选中 = 播放控制器.AI字幕已启用
        ' 弹幕与字幕分轨：弹幕有自己的呈现器，节拍跟随视频（见 播放器弹幕图层呈现器）。
        ' 字幕仍走 播放器字幕叠加呈现器，保留它那套为静态内容设计的节拍与去重。
        弹幕图层呈现器 = New 播放器弹幕图层呈现器(画面控件,
            AddressOf 播放控制器.安全读取快照,
            AddressOf 播放控制器.提交弹幕图层,
            Function() If(设置.实例对象.弹幕已启用, 播放控制器.当前弹幕, Nothing),
            设置.实例对象.创建弹幕显示配置())
        歌词图层呈现器 = New 播放器歌词呈现器(画面控件,
            AddressOf 播放控制器.安全读取快照,
            Function() If(设置.实例对象.启用歌词支持, 播放控制器.当前歌词, Nothing),
            Function() 设置.实例对象.渲染封面图 AndAlso 播放控制器.当前音乐有封面,
            AddressOf 播放控制器.提交歌词图层, AddressOf 创建歌词呈现设置)
        ' VSR 与自动 HDR 的逐帧判定态进 Tab 图层：内核静默跳过时，那是用户唯一能看见它的地方。
        ' 两者都现读，不走各自控制器的缓存——那份只在开页与勾选时更新，恰好错过内核真正
        ' 做判定的那一刻。文本由 播放器会话 侧组好（判词 + 一句人话），图层不再拼字段。
        信息图层呈现器 = New 播放器信息图层呈现器(画面控件,
            AddressOf 播放控制器.安全读取快照, AddressOf 播放控制器.安全读取媒体信息,
            Function() 播放控制器.当前媒体路径, Function() 播放控制器.当前字幕,
            Function() 播放控制器.当前弹幕, AddressOf 播放控制器.读取定时文字状态,
            AddressOf 播放控制器.读取弹幕状态, Function() 播放控制器.WASAPI模式,
            AddressOf 播放控制器.读取色彩变换内容描述,
            AddressOf 播放控制器.读取色彩变换外部峰值尼特,
            AddressOf 播放控制器.提交播放器信息图层,
            AddressOf 播放控制器.读取视频超分辨率图层文本,
            AddressOf 播放控制器.读取视频自动HDR图层文本,
            AddressOf 播放控制器.读取色彩变换合成文本,
            AI字幕状态提供器:=Function() AI字幕控制器?.性能图层文本(If(字幕图层呈现器?.AI字幕呈现毫秒, -1)),
            直通文本提供器:=AddressOf 播放控制器.音频直通图层文本,
            蓝牙补偿提供器:=AddressOf 播放控制器.蓝牙补偿图层文本,
            渲染引擎提供器:=AddressOf 播放控制器.实际渲染引擎,
            解码设备名提供器:=AddressOf 播放控制器.解码GPU显示文本)
        信息图层呈现器.应用全局字体(设置.实例对象.字体)
    End Sub

    Private Async Sub 恢复LakeUI渲染后端()
        Try
            Await LakeUI.GlobalOptions.WaitForFirstFrameAsync().WaitAsync(TimeSpan.FromSeconds(10))
            If Not 正在关闭 AndAlso 设置.实例对象.LakeUI渲染引擎 = LakeUI.RenderBackend.Direct3D12 Then
                Await LakeUI渲染后端.尝试切换Async(LakeUI.RenderBackend.Direct3D12)
            End If
        Catch ex As Exception
            Debug.WriteLine("恢复 LakeUI 渲染引擎失败：" & ex.Message)
        End Try
    End Sub

    Private Sub Form1_Shown(sender As Object, e As EventArgs) Handles Me.Shown
        If Not 核心文件检查通过 Then
            完成界面首绘()
            BeginInvoke(Sub()
                            If Not 启动修复FFmpeg核心(核心文件错误说明) Then
                                Close()
                                Return
                            End If
                            完成主窗口启动()
                        End Sub)
            Return
        End If
        完成主窗口启动()
    End Sub

    ''' <summary>启动时没有可用 FFmpeg 核心：弹出 FFmpeg 核心管理页，绑定成功后原地重试初始化，无需重启。</summary>
    Private Function 启动修复FFmpeg核心(初始错误 As String) As Boolean
        Dim 错误 = 初始错误
        Do
            核心文件错误说明 = 错误
            Dim 设置页 As Form设置 = Nothing
            Try
                设置页 = New Form设置()
                设置窗口 = 设置页
                If 设置页.显示FFmpeg核心启动引导(错误) <> DialogResult.OK Then Return False
            Finally
                If 设置页 IsNot Nothing Then
                    If ReferenceEquals(设置窗口, 设置页) Then 设置窗口 = Nothing
                    设置页.Dispose()
                End If
            End Try
            错误 = 尝试初始化核心和播放器()
            If String.IsNullOrEmpty(错误) Then Return True
        Loop
    End Function

    Private Sub 完成主窗口启动()
        ' "最大化窗口"模式：chrome Attach 已在 Load 完成，这里再置最大化不会被接管重置。
        If 设置.实例对象.启动窗口最大化 AndAlso WindowState <> FormWindowState.Maximized Then
            WindowState = FormWindowState.Maximized
        End If

        启动解锁轮询()
        If 设置.实例对象.LakeUI渲染引擎 = LakeUI.RenderBackend.Direct3D12 Then
            BeginInvoke(New Action(AddressOf 恢复LakeUI渲染后端))
        End If

        Dim 启动文件 = My.Application.取出待处理启动文件()
        Dim 请求文件 = If(String.IsNullOrEmpty(待打开外部文件), 启动文件, 待打开外部文件)
        待打开外部文件 = String.Empty
        ' 排在 Load/Shown 产生的布局回调之后，再同步提交整棵控件树。
        BeginInvoke(Sub()
                        完成界面首绘()
                        ' 任务栏按钮在窗口真正可见（解除 DWM Cloak）之后才存在；此时再挂接，
                        ' 由 LakeUI 直接向当前任务栏按钮注册，不必赌 TaskbarButtonCreated 消息是否已错过。
                        初始化任务栏缩略图()
                        If Not String.IsNullOrEmpty(请求文件) Then 打开外部文件(请求文件)
                    End Sub)
        ' 【2026-11-06 图片/视频启动分流】图片启动（画面优先）：chrome 与图层群延后到
        ' 图片上屏之后——消息队列按序执行，上面的委托先完成首绘 + 开图（图片上屏），
        ' 才轮到这两条。这正是延后的目的：BeginInvoke 只是排队，若同步调用就会抢在
        ' 图片前面（43a7f90 的关键细节）。a8934a2 同 exe A/B（n=16）：T2 −352.5 ms
        ' （p=0，32/32 无废轮）——Attach/图层与开图在消息队列里重叠，不挡首帧。
        ' 关闭竞争守卫（LIFECYCLE）：队列消化前窗体可能已进入关闭流程，此时不 Attach；
        ' 创建图层呈现器 自带幂等早退。视频/音乐/无文件启动不加队列（chrome+图层
        ' 已在 Load 同步完成，上游 30b2a7e 形态逐字不变）。
        If 本次启动图片优先 Then
            BeginInvoke(Sub()
                            If Not 正在关闭 Then
                                ThisIsYourWindow1.Attach(Me)
                                ' 图片打开事件可能发生在 Attach 之前；chrome 接管后重放一次内容尺寸。
                                窗口布局控制器?.界面已就绪()
                            End If
                        End Sub)
            BeginInvoke(Sub() 创建图层呈现器())
        End If

        ' 启动优先级降回（P0-1：只在显式 opt-in FFF_STARTUP_PRIORITY=1 时存在）：默认路径
        ' 不拉高，启动优先级已拉高 恒为 False，本线程根本不起（判断在 ApplicationEvents.vb）。
        ' 守卫仍用字段而非常量，保留 start /high 等外部启动的原始 class 恢复语义；逻辑不动。
        If My.MyApplication.启动优先级已拉高 Then
            Dim 降回线程 As New Thread(Sub()
                Try
                    Thread.Sleep(1500)
                    Using 降回进程 As System.Diagnostics.Process = System.Diagnostics.Process.GetCurrentProcess()
                        If My.MyApplication.启动优先级已拉高 AndAlso
                            降回进程.PriorityClass = ProcessPriorityClass.High Then
                            降回进程.PriorityClass = My.MyApplication.启动期原始优先级
                        End If
                    End Using
                Catch
                End Try
            End Sub) With {.IsBackground = True, .Name = "启动优先级降回"}
            降回线程.Start()
        End If

        ' 启动期 CPU 放置的兜底释放（docs/146）：正常路径由内核在首帧呈现时自己结束；
        ' 用户只是打开软件、没有媒体可放时首帧永远不来，这里 3 s 兜底，避免进程默认
        ' CPU 集合常驻到播放期（那会静默改变解码/音频线程的落点）。
        If My.MyApplication.启动CPU放置已启用 Then
            Dim 放置结束线程 As New Thread(Sub()
                Try
                    Thread.Sleep(3000)
                    播放器原生接口.启动期CPU放置结束()
                Catch
                End Try
            End Sub) With {.IsBackground = True, .Name = "启动CPU放置结束"}
            放置结束线程.Start()
        End If
    End Sub

    ' 可选扩展模块：启动探测并限时解锁一次；缺席或已解锁不弹。
    Private Const 解锁最大尝试次数 As Integer = 5
    Private Const 解锁弹窗最早毫秒 As Long = 1000
    Private Const 解锁弹窗最晚毫秒 As Long = 60000

    Private 解锁轮询计时器 As LakeUI.PrecisionTimer
    Private 解锁轮询起点 As Long
    Private 解锁轮询已收工 As Boolean

    Private Function 创建UI计时器(毫秒 As Integer) As LakeUI.PrecisionTimer
        Return New LakeUI.PrecisionTimer With {
            .Interval = 毫秒, .SynchronizingObject = Me,
            .DispatchMode = LakeUI.PrecisionTimer.DispatchModeEnum.NonBlocking,
            .OverrunPolicy = LakeUI.PrecisionTimer.OverrunPolicyEnum.Drop
        }
    End Function

    Private Sub 启动解锁轮询()
        解锁轮询起点 = Environment.TickCount64
        解锁轮询已收工 = False
        解锁轮询计时器 = 创建UI计时器(1000)
        AddHandler 解锁轮询计时器.Tick, AddressOf 解锁轮询_Tick
        解锁轮询计时器.Start()
    End Sub

    Private Sub 解锁轮询_Tick(sender As Object, e As EventArgs)
        If 正在关闭 OrElse Not ReferenceEquals(sender, 解锁轮询计时器) OrElse Not 解锁轮询计时器.IsRunning Then Return
        If 解锁轮询已收工 Then
            停止解锁轮询()
            Return
        End If
        Try
            Dim 已过毫秒 = Environment.TickCount64 - 解锁轮询起点
            If 已过毫秒 < 解锁弹窗最早毫秒 Then Return
            If 已过毫秒 > 解锁弹窗最晚毫秒 Then
                解锁轮询已收工 = True
                停止解锁轮询()
                Return
            End If

            Dim 原因 As String = Nothing
            Select Case 外部模块接口.探测(原因)
                Case 外部模块接口.模块在场形态.已锁定
                    ' 命中唯一该弹的一格：先收工再生弹，保证"每进程至多一次"。
                    解锁轮询已收工 = True
                    停止解锁轮询()
                    解锁对话框循环()
                Case 外部模块接口.模块在场形态.缺席
                    ' DLL 可能稍后才出现：窗口内继续等。
                Case Else
                    ' 已解锁：没有可解锁的路径，收工。
                    解锁轮询已收工 = True
                    停止解锁轮询()
            End Select
        Catch ex As Exception
            ' 轮询异常不打扰用户：下一跳再试，窗口到点自然收工。
        End Try
    End Sub

    Private Sub 停止解锁轮询()
        If 解锁轮询计时器 IsNot Nothing Then
            解锁轮询计时器.Stop()
            解锁轮询计时器.Dispose()
            解锁轮询计时器 = Nothing
        End If
    End Sub

    Private Sub 启动蓝牙延迟计时器()
        停止蓝牙延迟计时器()
        蓝牙延迟计时器 = 创建UI计时器(500)
        AddHandler 蓝牙延迟计时器.Tick, AddressOf 蓝牙延迟计时器_Tick
        蓝牙延迟计时器.Start()
    End Sub

    Private Sub 停止蓝牙延迟计时器()
        If 蓝牙延迟计时器 IsNot Nothing Then
            蓝牙延迟计时器.Stop()
            RemoveHandler 蓝牙延迟计时器.Tick, AddressOf 蓝牙延迟计时器_Tick
            蓝牙延迟计时器.Dispose()
            蓝牙延迟计时器 = Nothing
        End If
    End Sub

    Private Sub 启动播放进度计时器()
        停止播放进度计时器()
        播放进度计时器 = 创建UI计时器(15000)
        AddHandler 播放进度计时器.Tick, AddressOf 播放进度计时器_Tick
        播放进度计时器.Start()
    End Sub

    Private Sub 停止播放进度计时器()
        If 播放进度计时器 IsNot Nothing Then
            播放进度计时器.Stop()
            RemoveHandler 播放进度计时器.Tick, AddressOf 播放进度计时器_Tick
            播放进度计时器.Dispose()
            播放进度计时器 = Nothing
        End If
    End Sub

    Private Sub 播放进度计时器_Tick(sender As Object, e As EventArgs)
        If 正在关闭 OrElse Not ReferenceEquals(sender, 播放进度计时器) OrElse Not 播放进度计时器.IsRunning Then Return
        If 正在关闭 Then Return
        Try
            播放控制器?.保存当前播放进度()
        Catch ex As Exception
        End Try
    End Sub

    Private Sub 蓝牙延迟计时器_Tick(sender As Object, e As EventArgs)
        If 正在关闭 OrElse Not ReferenceEquals(sender, 蓝牙延迟计时器) OrElse Not 蓝牙延迟计时器.IsRunning Then Return
        Try
            Dim 端点 = If(设置窗口?.正在显示设备页 = True, 蓝牙音频检测器.检测默认输出(), Nothing)
            播放控制器?.应用蓝牙音频延迟(端点)
            设置窗口?.刷新实时设置页(端点)
        Catch ex As Exception
        End Try
    End Sub

    ' 设置页改开关/额外提前量后立即生效；不等下一次 500ms 轮询。
    Friend Sub 应用蓝牙音频延迟()
        播放控制器?.应用蓝牙音频延迟()
    End Sub

    ''' <summary>时间码闭环：输入 6 个英文单词 → 提交 → 错了再来（有上限）→ 接受或放弃。码不落日志。
    ''' 只由 <see cref="解锁轮询_Tick"/> 调用（每进程至多一次）。</summary>
    Private Sub 解锁对话框循环()
        Dim 初始提示 As String =
            "检测到可选扩展模块「" & 外部模块接口.显示名称() & "」，但尚未解锁。" & vbCrLf &
            "请输入时间码（6 个英文单词，约 3 分钟内有效）；留空或取消则本次按基础画面播放。"
        For 尝试 As Integer = 1 To 解锁最大尝试次数
            Dim 提示文本 As String
            If 尝试 = 1 Then
                提示文本 = 初始提示
            Else
                提示文本 = "时间码不正确，请重新输入。（第 " & 尝试.ToString() & " / " &
                    解锁最大尝试次数.ToString() & " 次）" & vbCrLf &
                    "留空或取消则本次按基础画面播放。"
            End If

            Dim 码 = LakeUI.ExInputBox(Me, 提示文本, "扩展模块解锁")
            If String.IsNullOrWhiteSpace(码) Then Return   ' 取消 / 空输入 ⇒ 放弃，静默

            Dim 整理 = 外部模块接口.规范六词时间码(码)
            If 整理 Is Nothing Then Continue For

            Dim 详情 As String = Nothing
            Select Case 外部模块接口.提交解锁码(整理, 详情)
                Case 外部模块接口.解锁结果.已接受
                    ' 泵的补装载预算可能已经用尽（用户输码慢于 60 秒）：显式唤醒，
                    ' 否则这一场播放不会开始注入，而用户已经看到“已解锁”。
                    播放控制器?.唤醒色彩变换通路()
                    If 设置窗口 IsNot Nothing AndAlso Not 设置窗口.IsDisposed Then
                        设置窗口.刷新扩展设置页(True)
                    End If
                    LakeUI.ExOverlayMsgBox(Me, "扩展模块已解锁。",
                        MsgBoxStyle.Information Or MsgBoxStyle.OkOnly, "扩展模块解锁")
                    Return

                Case 外部模块接口.解锁结果.已接受未落盘
                    ' 时间码是对的，但本机保险箱没能保存密钥（无 TPM 且软件保险箱也写不进）：
                    ' 本次进程能用，重启后要重输时间码。必须说清，否则用户以为"没成功"。
                    播放控制器?.唤醒色彩变换通路()
                    If 设置窗口 IsNot Nothing AndAlso Not 设置窗口.IsDisposed Then
                        设置窗口.刷新扩展设置页(True)
                    End If
                    LakeUI.ExOverlayMsgBox(Me,
                        "时间码已通过，但本机保险箱未能保存密钥：本次运行可用，重启后需要重新输入时间码。",
                        MsgBoxStyle.Exclamation Or MsgBoxStyle.OkOnly, "扩展模块解锁")
                    Return

                Case 外部模块接口.解锁结果.被拒
                    ' 时间码不对：换文案再给一次机会（详情只进调试输出，不含码）。
                    Continue For

                Case Else
                    ' 模块够不到解锁入口时直接放弃。
                    Return
            End Select
        Next
        ' 连续错满上限：放弃，回到"本次按基础层出画"，不再打扰（重启后恢复）。
    End Sub


    Private Sub Form1_FormClosed(sender As Object, e As FormClosedEventArgs) Handles Me.FormClosed
        正在关闭 = True
        任务栏缩略图?.Dispose()
        任务栏缩略图 = Nothing
        播放列表数据.取消自动扫描()
        前后预取控制器?.释放()
        停止解锁轮询()
        停止蓝牙延迟计时器()
        ' 播放进度：先抓当前会话最后一笔，再清理失效条目。两者失败都不影响退出，
        ' 所以不弹窗、不阻断——进度文件只是可丢的运行数据。
        停止播放进度计时器()
        Try
            If 设置.实例对象.播放进度记忆 Then
                播放控制器?.保存当前播放进度(立即落盘:=True)
                播放进度存储.退出时清理()
            Else
                ' 开关关闭：不再保留进度。退出即清空，避免关闭后仍留下含路径的 JSON。
                播放进度存储.清空()
            End If
        Catch ex As Exception
        End Try
        设置.退出时保存设置()
        RemoveHandler ThisIsYourWindow1.FullScreenChanged, AddressOf ThisIsYourWindow1_FullScreenChanged
        全屏交互控制器?.Dispose()
        视角360控制器?.Dispose()
        RemoveHandler 方向键快捷键已请求, AddressOf 图片浏览控制器.处理方向键快捷键
        If 图片浏览控制器 IsNot Nothing Then RemoveHandler 图片浏览控制器.图片模式已变化, AddressOf 图片浏览控制器_图片模式已变化
        图片浏览控制器?.Dispose()
        If 视图旋转控制器 IsNot Nothing Then
            If 播放控制器 IsNot Nothing Then
                ' 与安装处同一个方法组；显式委托实例避免 BC42328 的宽松转换歧义。
                RemoveHandler 播放控制器.媒体已打开,
                    New EventHandler(Of 播放器媒体事件参数)(AddressOf 视图旋转控制器.媒体已打开)
            End If
            视图旋转控制器.Dispose()
        End If
        If 视频超分辨率控制器 IsNot Nothing Then
            If 播放控制器 IsNot Nothing Then
                RemoveHandler 播放控制器.媒体已打开,
                    New EventHandler(Of 播放器媒体事件参数)(AddressOf 视频超分辨率控制器.媒体已打开)
            End If
            视频超分辨率控制器.Dispose()
        End If
        If 视频自动HDR控制器 IsNot Nothing Then
            If 播放控制器 IsNot Nothing Then
                RemoveHandler 播放控制器.媒体已打开,
                    New EventHandler(Of 播放器媒体事件参数)(AddressOf 视频自动HDR控制器.媒体已打开)
            End If
            视频自动HDR控制器.Dispose()
        End If
        If AI字幕控制器 IsNot Nothing Then
            ' 必须在 字幕图层呈现器 释放之前：控制器 Dispose 内部先停 worker 再放状态机，
            ' 而卸 tap 要用播放控制器的会话句柄 —— 此时它还活着。
            If 播放控制器 IsNot Nothing Then
                RemoveHandler 播放控制器.媒体已打开,
                    New EventHandler(Of 播放器媒体事件参数)(AddressOf AI字幕控制器.媒体已打开)
            End If
            AI字幕控制器.Dispose()
            AI字幕控制器 = Nothing
        End If
        光盘控制器?.Dispose()
        画面菜单控制器?.Dispose()
        窗口布局控制器?.释放()
        界面呈现器?.释放()
        信息图层呈现器?.释放()
        歌词图层呈现器?.Dispose()
        弹幕图层呈现器?.释放()
        If AI字幕控制器 IsNot Nothing Then
            If 字幕图层呈现器 IsNot Nothing Then
            End If
            If 播放控制器 IsNot Nothing Then
                RemoveHandler 播放控制器.媒体已打开,
                    New EventHandler(Of 播放器媒体事件参数)(AddressOf AI字幕控制器.媒体已打开)
            End If
            ' Dispose 内部先停 worker 再放状态机；此时播放控制器尚未释放，句柄还有效。
            AI字幕控制器.Dispose()
        End If
        字幕图层呈现器?.释放()
        流选择器?.Dispose()
        媒体信息窗口?.Close()
        媒体信息窗口 = Nothing
        播放列表窗口?.Dispose()
        显示器唤醒?.释放()
        播放控制器?.释放()
        播放器按钮图标资源.清除(MB_播放和暂停, MB_停止, MB_倒退或上一个, MB_快进或下一个,
            MB_打开文件, MB_软件设置, MB_播放列表, MB_剪辑区间模式, MB_查看当前媒体信息, MB_选择流)
        按钮图标?.Dispose()
        设置.释放SP资源()
        当前主窗体 = Nothing
    End Sub

    Private Sub ThisIsYourWindow1_FullScreenChanged(
        sender As Object, e As LakeUI.ThisIsYourWindow.FullScreenChangedEventArgs)
        If e.HostForm Is Me AndAlso Not 正在关闭 Then
            全屏交互控制器?.设置全屏状态(e.IsFullScreen)
            窗口布局控制器?.设置全屏状态(e.IsFullScreen)
        End If
    End Sub

    Private Sub 剪辑区间控制器_模式已变化(sender As Object, e As 剪辑区间模式变化事件参数)
        界面呈现器.设置精确时间戳(e.已启用)
        全屏交互控制器?.剪辑区间模式已变化()
    End Sub

    Private Sub 图片浏览控制器_图片模式已变化(sender As Object, e As EventArgs)
        界面呈现器?.设置图片模式(图片浏览控制器.图片模式已启用)
    End Sub

    ''' <summary>光标锚定缩放：交给 3FP 内核执行，它在拟合盒与平移映射上信息完整，
    ''' 能保证锚点下的内容不动；宿主自己改缩放只能绕画面中心放大，光标处会漂走。
    ''' 旧内核没有 FFF3FP_ZoomViewAt 时返回 False，控制器回退到旧行为。</summary>
    Private Function 图片光标锚定缩放(倍数 As Single, 锚点水平 As Single, 锚点垂直 As Single,
                                       ByRef 结果缩放 As Single) As Boolean
        If 播放控制器 Is Nothing Then Return False
        Return 播放控制器.光标锚定缩放(倍数, 锚点水平, 锚点垂直, 结果缩放)
    End Function

    Private Sub MB_打开文件_Click(sender As Object, e As EventArgs) Handles MB_打开文件.Click
        If 正在关闭 Then Return
        Using 对话框 As New OpenFileDialog With {
            .CheckFileExists = True,
            .Filter = "所有文件|*.*|" & 播放列表.相机RAW格式筛选器,
            .Multiselect = True,
            .RestoreDirectory = True,
            .Title = "打开媒体或替换歌词/字幕/弹幕"
        }
            If 对话框.ShowDialog(Me) = DialogResult.OK Then 打开或替换文件(对话框.FileNames)
        End Using
    End Sub

    Private Sub 画面控件_文件拖入(sender As Object, e As 播放器文件拖入事件参数)
        If e Is Nothing OrElse e.文件路径 Is Nothing Then Return
        打开或替换文件(e.文件路径)
    End Sub

    Friend Sub 打开命令行文件(参数 As IEnumerable(Of String))
        Dim 文件路径 = 取得命令行文件(参数)
        If String.IsNullOrEmpty(文件路径) OrElse 正在关闭 Then Return
        If InvokeRequired Then
            BeginInvoke(Sub() 打开命令行文件({文件路径}))
            Return
        End If
        打开外部文件(文件路径)
    End Sub

    Friend Shared Function 取得命令行文件(参数 As IEnumerable(Of String)) As String
        If 参数 Is Nothing Then Return String.Empty
        Return If(参数.Select(Function(x) If(媒体路径.规范网络路径(x), 光盘路径.取得媒体路径(x))).
            FirstOrDefault(Function(x) x IsNot Nothing), String.Empty)
    End Function

    Private Sub 打开外部文件(文件路径 As String)
        If 正在关闭 OrElse String.IsNullOrEmpty(文件路径) Then Return
        If Not 核心文件检查通过 OrElse 播放控制器 Is Nothing Then
            待打开外部文件 = 文件路径
            Return
        End If
        If WindowState = FormWindowState.Minimized Then WindowState = FormWindowState.Normal
        If Not Visible Then Show()
        Activate()
        BringToFront()
        打开或替换文件(文件路径)
    End Sub

    Private Async Sub 打开或替换文件(路径 As IEnumerable(Of String))
        If 路径 Is Nothing OrElse 正在关闭 Then Return
        Dim 输入 = 路径.ToArray()
        Dim 存在的文件 As String()
        Try
            存在的文件 = Await 媒体路径.扫描打开路径Async(输入)
        Catch ex As TimeoutException
            If Not 正在关闭 Then LakeUI.ExOverlayMsgBox(Me,
                "网络文件夹扫描超过 10 秒，已停止等待。请检查网络连接或共享权限。",
                MsgBoxStyle.Exclamation Or MsgBoxStyle.OkOnly, "网络文件夹扫描超时")
            Return
        End Try
        If 正在关闭 OrElse 存在的文件.Length = 0 Then Return
        If 存在的文件.Length > 1 Then
            添加并打开多个媒体文件(存在的文件)
            Return
        End If
        打开或替换单个文件(存在的文件(0))
    End Sub

    Friend Shared Function 取得打开路径(路径 As IEnumerable(Of String)) As String()
        If 路径 Is Nothing Then Return Array.Empty(Of String)()
        Return 媒体路径.展开打开路径(路径)
    End Function

    Private Sub 打开或替换文件(路径 As String)
        打开或替换文件({路径})
    End Sub

    Private Sub 添加并打开多个媒体文件(路径 As IEnumerable(Of String))
        Dim 媒体文件 = 路径.Where(Function(x) 光盘路径.是光盘路径(x) OrElse
                                      播放列表.是支持的媒体文件(x)).ToArray()
        If 媒体文件.Length = 0 Then Return

        播放列表数据.取消自动扫描()
        播放列表数据.添加多个(媒体文件)
        Dim 首个路径 = 媒体文件(0)
        播放列表数据.选择路径(首个路径)
        播放控制器.打开媒体(首个路径, 从播放列表:=True)
    End Sub

    Private Sub 打开或替换单个文件(路径 As String)
        If 光盘路径.是光盘路径(路径) Then
            播放列表数据.取消自动扫描()
            播放列表数据.添加(路径)
            播放列表数据.选择路径(路径)
            播放控制器.打开媒体(路径)
        ElseIf LRC歌词自动加载器.是支持的歌词文件(路径) Then
            播放控制器.替换歌词(路径)
        ElseIf 外部字幕自动加载器.是支持的字幕文件(路径) Then
            播放控制器.替换字幕(路径)
        ElseIf 弹幕自动加载器.是支持的弹幕文件(路径) Then
            播放控制器.替换弹幕(路径)
        ElseIf 外部音频自动加载器.是支持的音频文件(路径) AndAlso
            播放控制器.当前媒体是视频 Then
            播放控制器.加载外部音轨(路径)
        Else
            后台任务.观察(播放列表数据.从媒体扫描同目录Async(路径))
            播放控制器.打开媒体(路径)
        End If
    End Sub

    Private Sub 播放控制器_状态已变化(sender As Object, e As EventArgs)
        If Not 正在关闭 Then
            显示器唤醒?.更新(播放控制器.安全读取快照())
            ' 设备热切换/WASAPI 模式变化/回退都会走到这里：重探一次媒体信息，
            ' 让输出徽章的传统态布局跟着真实端点走（媒体信息里的输出声道数
            ' 是内核按当前 renderer 的 mix 格式回的）。
            界面呈现器.更新音频流信息(播放控制器.安全读取媒体信息())
            界面呈现器.刷新()
            刷新系统媒体状态()
        End If
    End Sub

    Private Sub 播放控制器_媒体已打开(sender As Object, e As 播放器媒体事件参数)
        If 正在关闭 Then Return
        显示器唤醒?.更新(e.快照)
        If Not 播放列表数据.选择路径(e.文件路径) Then
            待选中播放列表路径 = e.文件路径
        Else
            待选中播放列表路径 = String.Empty
        End If
        播放列表窗口?.更新正在播放项()
        当前弹幕路径 = String.Empty
        更新弹幕按钮可见性()
        字幕图层呈现器?.使图层失效()
        弹幕图层呈现器?.使图层失效()
        歌词图层呈现器?.使图层失效()
        信息图层呈现器?.使内容失效()
        Dim 光盘标题 = If(光盘路径.是光盘路径(e.文件路径) AndAlso Directory.Exists(e.文件路径), e.文件路径.TrimEnd("\"c, "/"c), Path.GetFileName(e.文件路径))
        Text = 光盘标题
        界面呈现器.媒体已打开(e.保留剪辑区间)
        界面呈现器.更新媒体信息(e.媒体信息, e.快照)
        ' 原生每张开图都把 gainMapEnabled_ 复位为启用，宿主镜像同步复位——
        ' 否则上一张图切到"原始"后，新图按钮会误显示成"原始"。
        播放控制器.GainMap已启用 = True
        ' IAMF 空间音频声明（docs/52 验收 #6 的产品拍板：UI 声明即可）。
        ' 调试层的"声场："行要手动开信息层才可见；libiamf 接管与否决定用户听到
        ' 的是沉浸声渲染还是降级下混，值得在打开媒体时主动声明一次。
        ' 内容声道数小于渲染目标时补一句（libiamf 对缺失声道填数字静音），
        ' 避免 7.1 素材被声明成 7.1.4 而四只顶置音箱实际无声。
        If e.快照 IsNot Nothing AndAlso e.快照.IAMF已接管 Then
            Dim 布局 = e.快照.IAMF布局名
            Dim 声明 = If(String.IsNullOrEmpty(布局),
                $"IAMF 空间音频 · {e.快照.IAMF声道数} 声道",
                $"IAMF 空间音频 · {布局}（{e.快照.IAMF声道数} 声道）")
            If e.快照.IAMF内容声道数 > 0 AndAlso
                e.快照.IAMF内容声道数 < e.快照.IAMF声道数 Then
                声明 &= $"，内容 {e.快照.IAMF内容声道数} 声道"
            End If
            信息图层呈现器?.显示操作信息(声明, &HFF55E7EAUI, "IAMF")
        End If
        视角360控制器?.媒体已打开(e.文件路径, e.媒体信息, e.快照)
        图片浏览控制器?.媒体已打开(e.媒体信息, e.快照)
        界面呈现器.设置图片模式(图片浏览控制器 IsNot Nothing AndAlso 图片浏览控制器.图片模式已启用)
        界面呈现器.刷新()
        If e.恢复进度 IsNot Nothing AndAlso e.恢复进度.Value > TimeSpan.FromSeconds(1) Then
            信息图层呈现器?.显示操作信息(
                "已从 " & 格式化播放进度(e.恢复进度.Value) & " 继续播放", &HFF69DF8BUI, "播放进度")
        End If
        Dim 内容尺寸 = 解析内容尺寸(e.快照, e.媒体信息)
        If 播放控制器.当前媒体是视频 Then
            If e.打开尺寸策略.HasValue Then
                当前视频打开尺寸策略 = e.打开尺寸策略
                Dim 策略 = 解析视频打开尺寸策略(当前视频打开尺寸策略)
                窗口布局控制器?.设置内容尺寸模式(策略 = 视频打开尺寸策略.内容原始尺寸, 立即应用:=False)
                窗口布局控制器?.应用内容原始尺寸(内容尺寸, 播放控制器.当前视图旋转)
                ' "最大化窗口"模式：启动时已最大化，媒体打开的尺寸策略不再把窗口缩回。
                If Not 设置.实例对象.启动窗口最大化 Then
                    窗口布局控制器?.应用视频打开尺寸(策略, 设置.实例对象.取得初始画面尺寸())
                End If
            End If
        Else
            当前视频打开尺寸策略 = Nothing
            窗口布局控制器?.设置内容尺寸模式(设置.实例对象.内容原始尺寸模式, 立即应用:=False)
            窗口布局控制器?.应用内容原始尺寸(内容尺寸, 播放控制器.当前视图旋转)
        End If
        ' 纯音频/无视频没有内容尺寸；内容模式启动时跳过了初始画面尺寸，这里补回默认画面尺寸，
        ' 否则会停在设计器默认的大窗口。图片和视频的内容尺寸非空，不会走到这里。
        ' "最大化窗口"模式下同样跳过：窗口保持启动时的最大化。
        If 内容尺寸.IsEmpty AndAlso Not 播放控制器.当前媒体是视频 AndAlso
            Not 设置.实例对象.启动窗口最大化 Then
            窗口布局控制器?.应用初始画面尺寸(设置.实例对象.取得初始画面尺寸())
        End If
        ' 媒体已打开事件会在“原位重开”和“会话打开完成”两条路径各触发一次；
        ' 注册方法内部按 路径+标题+艺术家+专辑+专辑艺术家+轨道号+显示类型 签名去重，
        ' 重复事件不会重复 Update 卡片。
        注册系统媒体卡片(e.媒体信息, e.文件路径)
        尝试发布系统媒体缩略图(首帧已呈现:=False)
    End Sub

    ''' <summary>快照优先；快照尺寸缺失时回落到媒体信息里的当前视频流。纯音频/无视频返回空。</summary>
    Private Shared Function 解析内容尺寸(快照 As 播放器快照, 信息 As 媒体信息) As Size
        If 快照 IsNot Nothing AndAlso 快照.视频宽度 > 0UI AndAlso 快照.视频高度 > 0UI Then
            Return New Size(CInt(快照.视频宽度), CInt(快照.视频高度))
        End If
        If 信息?.流 Is Nothing Then Return Size.Empty
        Dim 当前索引 = If(快照 Is Nothing, -1, 快照.当前视频流)
        Dim 视频流 = 信息.流.FirstOrDefault(
            Function(流) 流.类型 = "video" AndAlso Not 流.是封面图 AndAlso
                (当前索引 < 0 OrElse 流.索引 = 当前索引))
        If 视频流 Is Nothing OrElse 视频流.宽度 <= 0 OrElse 视频流.高度 <= 0 Then Return Size.Empty
        Return New Size(视频流.宽度, 视频流.高度)
    End Function

    ''' <summary>续播提示用：不足 1 小时显示 m:ss，超过显示 h:mm:ss。</summary>
    Private Shared Function 格式化播放进度(位置 As TimeSpan) As String
        Dim 总秒 = CLng(Math.Max(0.0R, 位置.TotalSeconds))
        Dim 时 = 总秒 \ 3600L
        Dim 分 = (总秒 Mod 3600L) \ 60L
        Dim 秒 = 总秒 Mod 60L
        If 时 > 0 Then
            Return 时.ToString() & ":" & 分.ToString("00") & ":" & 秒.ToString("00")
        End If
        Return 分.ToString() & ":" & 秒.ToString("00")
    End Function

    Private Sub 播放控制器_媒体已打开_前后预取(sender As Object, e As 播放器媒体事件参数)
        前后预取控制器?.媒体已打开(e.文件路径)
    End Sub

    ''' <summary>界面心跳里的双耳策略重放。幂等：目标与内核现值相同就不发命令，
    ''' 所以这条 100 ms 路径在稳态下只有四次原子读。</summary>
    Private Sub 播放控制器_同步双耳策略(sender As Object, e As EventArgs)
        If 正在关闭 Then Return
        播放控制器?.同步双耳策略()
    End Sub

    ''' <summary>用户拒绝直通后不立刻再问：这一次按跳过直通，下一次回到拒绝前的
    ''' 状态，第三次才重新弹。用户口径（2026-11-12）。</summary>
    Private 直通跳过一次 As Boolean
    ''' <summary>直通切换要等渲染器重建/回读，期间忽略连点，免得连弹窗。</summary>
    Private 正在切换音频输出 As Boolean

    ''' <summary>音频输出徽章：一个按钮循环"传统多声道 → HRTF → 源码直通"。
    ''' 徽章文本与点击位置都以**真实输出**为准（直通接管/双耳床被外部渲染器拥有），
    ''' 路由意图只作为"已请求但尚未生效"的过渡位。直通要独占模式，进之前弹一次
    ''' 确认；拒绝后按跳过规则走。退出直通同时回共享模式。</summary>
    Private Async Sub MB_双耳模式_Click(sender As Object, e As EventArgs) Handles MB_双耳模式.Click
        If 正在关闭 OrElse 正在切换音频输出 OrElse Not 播放控制器.是否有媒体 Then Return
        Dim 快照 = 播放控制器.安全读取快照()
        If 快照 Is Nothing Then Return
        Dim 状态 = 播放控制器.读取双耳状态()

        ' 直通中：点一下退出直通，回到传统多声道/立体声。
        If 快照.音频直通已接管 Then
            播放控制器.设置音频直通偏好(音频直通模式.关)
            If 播放控制器.WASAPI模式 = WASAPI共享模式.独占 Then 播放控制器.切换WASAPI模式()
            应用传统音频输出(状态)
            显示音频输出提示("音频输出：已退出源码直通", &HFFFFA85AUI)
            Return
        End If

        ' HRTF 真在渲染（或已请求且这条轨有床可渲染）：下一站是直通。
        Dim 有床可双耳 = 界面呈现器.当前音频声道数 > 2
        If 快照.音频双耳渲染生效 OrElse
            (有床可双耳 AndAlso 播放控制器.折算双耳策略(状态) = 双耳策略.强制双耳) Then
            Await 尝试进入源码直通Async()
            Return
        End If

        ' 传统：双耳可用且这条轨有床（>2 声道）才进 HRTF，否则 HRTF 对这条轨
        ' 永远不生效（2.0 没有床），直接尝试直通，不让用户点了个寂寞。
        If 状态.可用 AndAlso 有床可双耳 Then
            播放控制器.设置双耳策略(双耳策略.强制双耳)
            显示音频输出提示("双耳：HRTF 空间音频", &HFF55E7EAUI)
            Return
        End If
        Await 尝试进入源码直通Async()
    End Sub

    ''' <summary>传统输出：双声道端点压成强制立体声，多声道端点交回自动（跟随端点布局）。</summary>
    Private Sub 应用传统音频输出(状态 As 双耳状态)
        If 状态.可用 Then
            播放控制器.设置双耳策略(双耳策略.强制立体声)
        Else
            播放控制器.设置双耳策略(双耳策略.自动)
        End If
    End Sub

    Private Async Function 尝试进入源码直通Async() As Task
        If 直通跳过一次 Then
            直通跳过一次 = False
            应用传统音频输出(播放控制器.读取双耳状态())
            显示音频输出提示("音频输出：已跳过源码直通", &HFFFFA85AUI)
            Return
        End If
        If Not 确认切换到WASAPI独占模式() Then
            直通跳过一次 = True
            Return
        End If
        If 正在关闭 OrElse Not 播放控制器.是否有媒体 Then Return
        正在切换音频输出 = True
        Try
            If 播放控制器.WASAPI模式 = WASAPI共享模式.共享 Then 播放控制器.切换WASAPI模式()
            播放控制器.设置音频直通偏好(音频直通模式.自动)
            显示音频输出提示("正在进入源码直通…", &HFFFFA85AUI)
            ' 渲染器重建后内核会在下一个音频包重试接管；给一个短窗口回读，
            ' 没接管就把偏好和独占退回，避免徽章停在"直通"而实际还在解码。
            Await Task.Delay(1500)
            Dim 新快照 = 播放控制器.安全读取快照()
            If 新快照 IsNot Nothing AndAlso 新快照.音频直通已接管 Then
                显示音频输出提示("源码直通：已接管", &HFFFFA85AUI)
            Else
                播放控制器.设置音频直通偏好(音频直通模式.关)
                If 播放控制器.WASAPI模式 = WASAPI共享模式.独占 Then 播放控制器.切换WASAPI模式()
                显示音频输出提示("源码直通未生效，已回退解码", &HFFFFA85AUI)
            End If
        Finally
            正在切换音频输出 = False
        End Try
    End Function

    Private Sub 显示音频输出提示(文本 As String, 颜色 As UInteger)
        信息图层呈现器?.显示操作信息(文本, 颜色)
    End Sub

    ''' <summary>AI 字幕绘制扩展（PrecisionTimer 线程）：同一帧、同一图层 append
    ''' 文字命令；与外部 SRT 同底并存、AI 整块上移一行（决策 D4）。
    ''' 长句先按 DirectWrite 实测宽度折成至多 3 行、放不下逐级缩小字号，
    ''' 字幕整体永不越出视频区域。
    ''' 铁律：命令对象每帧新建、append 后不得修改——D3D present 线程会在提交期读它。
    ''' 任何失败只当本帧没有 AI 字幕，绝不影响既有字幕图层。</summary>
    Private Sub 播放控制器_播放结束(sender As Object, e As EventArgs)
        If 光盘路径.是光盘路径(播放控制器.当前媒体路径) Then Return
        If 正在关闭 Then Return
        ' SMTC 的“播放结束”不能一律 Stopped：有下一项时应发 Changing，
        ' 让系统面板知道旧曲目结束、下一首正在准备，而不是用户主动停止。
        ' 这里必须用只读 helper，不能靠 移动到播放结束后的项目() 判断——那会推进索引。
        Dim 有下一项 = 播放列表数据.播放结束后是否有下一项()
        发布系统媒体状态(If(有下一项, 系统媒体播放状态.变化中, 系统媒体播放状态.已停止))
        停止系统媒体心跳()
        ' 无下一项时状态虽然已是 Stopped，但按钮可用性还停留在上一帧 Playing；
        ' 这里重算一次，避免系统面板仍显示可暂停/可停止。有下一项时不刷新——
        ' 那个 Changing 是过渡态，随后打开下一项会重新发布卡片和按钮。
        If Not 有下一项 Then 刷新系统媒体状态()
        Dim 下一项 = 播放列表数据.移动到播放结束后的项目()
        If 下一项 IsNot Nothing Then
            播放列表数据.取消自动扫描()
            播放控制器.打开媒体(下一项.路径, 从播放列表:=True)
        End If
    End Sub

    Private Sub 播放控制器_播放错误(sender As Object, e As 播放器错误事件参数)
        ' 错误事件可能在 controller 的会话锁内同步抛出；直接弹模态框会泵消息，
        ' 让新的打开请求在锁内重入。统一排到下一次消息循环，等 Finally 放锁再上屏。
        If IsHandleCreated AndAlso Not IsDisposed Then
            Try
                BeginInvoke(New Action(Sub() 显示播放错误提示(e)))
            Catch ex As InvalidOperationException
            End Try
            Return
        End If
    End Sub

    Private Sub 显示播放错误提示(e As 播放器错误事件参数)
        If 正在关闭 Then Return
        关闭系统媒体卡片()
        Try
            LakeUI.ExOverlayMsgBox(Me, e.消息, MsgBoxStyle.Critical Or MsgBoxStyle.OkOnly, e.标题)
        Catch ex As Exception
        End Try
    End Sub

    ''' <summary>AI 字幕的操作提示：信息图层的消息列表与定时器都不是线程安全的，
    ''' 而 warning 来自 worker 的 result 线程（解码回退那条路同样可能是播放线程），
    ''' 统一 marshalling 回 UI 线程再上屏。失败必须安静——提示通道绝不能
    ''' 反咬播放或字幕。颜色取黄灯：与"解码回退"同一档语义，warning 不是
    ''' 良性通知（别用绿灯），也不是致命错误（不用弹窗）。</summary>
    Private Sub 安全显示操作信息(文本 As String)
        Try
            If 画面控件.InvokeRequired AndAlso 画面控件.IsHandleCreated Then
                画面控件.BeginInvoke(New Action(Of String)(AddressOf 安全显示操作信息), 文本)
                Return
            End If
            ' 句柄还没建（窗体未亮相）时无从 marshalling，也无从显示：静默丢弃。
            If Not 画面控件.IsHandleCreated Then Return
            If 正在关闭 Then Return
            信息图层呈现器?.显示操作信息(文本, &HFFF0D35DUI, "AI 字幕")
        Catch
            ' 控件已销毁/关闭竞态：丢一条提示无妨。
        End Try
    End Sub

    Private Sub 播放控制器_操作提示(sender As Object, e As 播放器操作提示事件参数)
        If 正在关闭 Then Return
        If e.弹出提示 Then
            LakeUI.ExOverlayMsgBox(Me, e.说明, MsgBoxStyle.Exclamation Or MsgBoxStyle.OkOnly, e.标题)
        Else
            信息图层呈现器?.显示操作信息(e.说明, &HFFF0D35DUI, "解码回退")
        End If
    End Sub

    Private Sub 播放控制器_跳转落点已确认(sender As Object, e As 播放器跳转请求事件参数)
        If 正在关闭 Then Return
        界面呈现器?.确认跳转落点(e.位置.TotalMilliseconds)
    End Sub

    <CodeAnalysis.SuppressMessage("Performance", "CA1861:不要将常量数组作为参数", Justification:="<挂起>")>
    Private Sub 播放控制器_HDR输出状态已确认(sender As Object, e As 播放器HDR状态事件参数)
        If 正在关闭 Then Return
        信息图层呈现器?.显示操作信息(e.说明, &HFF69DF8BUI, HDR操作提示键,
                            AddressOf 播放控制器.读取HDR操作提示)
        If Not e.可以强制开启 OrElse 正在显示HDR强制确认 OrElse 已跳过HDR强制确认 Then Return

        正在显示HDR强制确认 = True
        Try
            Dim 内容 = "Windows 未将当前显示设备报告为可用的 HDR 输出。部分智能电视不会向 Windows 提供完整、规范的 HDR 能力信息。可以尝试忽略检测结果强行创建真实 HDR 高亮输出。强制开启可能出现颜色异常、亮度错误或短暂黑屏；如果驱动拒绝 scRGB 色彩空间，播放器仍会自动回退到 SDR。"
            Dim 结果 = LakeUI.ExOverlayMsgBox(Me, 内容,
                {"忽略检测并强制开启", "保持 SDR"},
                "当前显示设备未报告 HDR 支持",
                MsgBoxStyle.Exclamation, 1)
            If 结果 = 0 AndAlso Not 正在关闭 Then
                播放控制器.强制开启HDR模式()
            Else
                已跳过HDR强制确认 = True
            End If
        Finally
            正在显示HDR强制确认 = False
        End Try
    End Sub

    Private Sub 播放控制器_外部字幕已加载(sender As Object, e As 播放器字幕事件参数)
        If 正在关闭 Then Return
        字幕图层呈现器?.使图层失效()
        信息图层呈现器?.显示操作信息($"已加载 {e.格式.ToString().ToUpperInvariant()} 字幕 · {Path.GetFileName(e.路径)}", &HFF55E7EAUI)
        信息图层呈现器?.使内容失效()
    End Sub

    Private Sub 播放控制器_字幕选择已变化(sender As Object, e As EventArgs)
        If Not 正在关闭 Then
            字幕图层呈现器?.使图层失效()
            信息图层呈现器?.使内容失效()
        End If
    End Sub

    Private Sub MB_选择流_Click(sender As Object, e As EventArgs) Handles MB_选择流.Click
        If Not 正在关闭 Then 流选择器?.显示()
    End Sub

    Private Sub MB_查看当前媒体信息_MouseClick(sender As Object, e As MouseEventArgs) Handles MB_查看当前媒体信息.MouseClick
        If 正在关闭 Then Return
        Select Case e.Button
            Case MouseButtons.Left
                显示媒体信息窗口()
            Case MouseButtons.Right
                切换媒体信息层()
        End Select
    End Sub

    Private Sub 显示媒体信息窗口()
        If 媒体信息窗口 Is Nothing OrElse 媒体信息窗口.IsDisposed Then
            媒体信息窗口 = New Form媒体信息(
                AddressOf 播放控制器.安全读取媒体信息,
                AddressOf 播放控制器.安全读取快照,
                AddressOf 播放控制器.读取定时文字状态,
                AddressOf 播放控制器.读取弹幕状态,
                Function() 播放控制器.当前字幕,
                Function() 播放控制器.当前弹幕,
                Function() 播放控制器.WASAPI模式,
                Function() 画面控件.ClientSize,
                AddressOf 播放控制器.读取音频峰值,
                AddressOf 播放控制器.读取输入音频峰值,
                AddressOf 播放控制器.安全读取诊断记录,
                Function() 播放控制器.当前媒体路径)
            AddHandler 媒体信息窗口.FormClosed,
                Sub(sender, args)
                    If Object.ReferenceEquals(sender, 媒体信息窗口) Then 媒体信息窗口 = Nothing
                End Sub
        End If
        媒体信息窗口.Location = 媒体信息窗口.居中于(Bounds)
        If 媒体信息窗口.WindowState = FormWindowState.Minimized Then
            媒体信息窗口.WindowState = FormWindowState.Normal
        End If
        If Not 媒体信息窗口.Visible Then 媒体信息窗口.Show(Me)
        媒体信息窗口.Activate()
        媒体信息窗口.BringToFront()
    End Sub

    Private Sub 切换媒体信息层()
        信息图层呈现器?.切换调试信息()
        MB_查看当前媒体信息.BackColor1 = Color.Transparent
        If 画面控件 IsNot Nothing AndAlso 画面控件.CanFocus Then 画面控件.Focus()
    End Sub

    <CodeAnalysis.SuppressMessage("Performance", "CA1861:不要将常量数组作为参数", Justification:="<挂起>")>
    Private Function 确认切换到WASAPI独占模式() As Boolean
        Dim 内容 = String.Join(vbCrLf, {String.Empty,
            "源码直通需要切换到 WASAPI 独占模式。是否继续？",
            String.Empty,
            "独占模式直通设备，能提供理论最佳音质，但也有诸多要求和限制：",
            String.Empty,
            "1. 再次提醒，如果您正戴着耳机，请立刻取下！",
            "2. 无法通过系统控制输出音量，请调整硬件设备旋钮或按键",
            "3. 其他应用无法发出任何声音，可能导致您错过重要事项",
            "4. 如果已经有应用占用了，则本应用会失败",
            "5. 安装在系统中的音效软件无法在独占模式工作",
            "6. 硬件设备必须支持对应的音频输出规格才能正常工作"})
        Return LakeUI.ExOverlayMsgBox(Me, 内容,
            {"我已取下耳机并确认切换独占模式", "现在不"},
            "如果您正戴着耳机，请立即取下！",
            MsgBoxStyle.Exclamation, 1) = 0
    End Function

    Private Sub 播放控制器_外部弹幕已加载(sender As Object, e As 播放器弹幕事件参数)
        If 正在关闭 Then Return
        当前弹幕路径 = e.路径
        更新弹幕按钮可见性()
        弹幕图层呈现器?.使图层失效()
        信息图层呈现器?.显示操作信息($"已加载 {e.数量} 条弹幕 · {Path.GetFileName(e.路径)}", &HFFFFA85AUI)
        信息图层呈现器?.使内容失效()
    End Sub

    Friend Sub 应用HDR峰值设置()
        播放控制器?.设置HDR峰值亮度(设置.实例对象.HDR峰值亮度)
    End Sub

    Friend Sub 应用SDR亮度设置()
        播放控制器?.设置SDR峰值亮度(设置.实例对象.HDR映射SDR参考亮度)
    End Sub

    Friend Sub 应用自动HDR模式设置()
        播放控制器?.应用自动HDR模式设置()
    End Sub

    Friend Sub 应用音频响度设置()
        播放控制器?.应用音频响度设置()
    End Sub

    Friend Sub 应用音频效果设置()
        播放控制器?.应用音频效果设置()
    End Sub

    ''' <summary>设置页 → 音频直通 的后端：把三态偏好同步进控制器（钉表/撤表与内核
    ''' 偏好都在会话侧），并在独占未开且非"关"时提示需要独占。</summary>
    Friend Sub 应用音频直通设置()
        播放控制器?.应用音频直通设置()
    End Sub

    Friend Sub 应用字幕设置()
        Dim 样式 = 设置.实例对象.创建SRT字幕样式()
        播放控制器?.当前字幕?.SRT生成器?.设置样式(样式)
        字幕图层呈现器?.应用SRT字幕样式(样式)
    End Sub

    Friend Sub 应用弹幕设置()
        弹幕图层呈现器?.应用弹幕设置(设置.实例对象.创建弹幕显示配置())
        更新弹幕按钮状态()
    End Sub

    ''' <summary>将 AI 字幕设置同步到 worker。
    ''' 字幕选择通过流选择器，宿主状态由 <see cref="同步AI字幕派生状态"/> 统一更新。</summary>
    Friend Sub 应用Ai字幕设置()
        If AI字幕控制器 Is Nothing Then Return
        Try
            AI字幕控制器.应用设置()
        Catch
            ' 同步失败不影响设置落盘；下次打开媒体时按设置值再试。
        End Try
    End Sub

    ''' <summary>AI 字幕启用态一变就要跟着动的宿主侧状态：
    ''' 纯音频（无视频轨）原本不驱动字幕图层，装了有效包才打开这条回退路径。
    ''' 关掉 AI 字幕就该把这条路径一起收回，否则呈现器还在按"有字幕要画"空转。</summary>
    Private Sub 同步AI字幕派生状态()
        If 字幕图层呈现器 Is Nothing Then Return
        字幕图层呈现器.使图层失效()
        字幕图层呈现器.AI字幕已选中 = 播放控制器.AI字幕已启用
    End Sub

    ' ── 设置页 → 视频超分辨率 的后端（10-18 从标题栏菜单移到这里）───────────────
    ' 原生调用与"新会话重放偏好"都留在 播放器视频超分辨率控制器 里，这里只做转发；
    ' 设置页不许自己再发一次 FFF3FP_SetVideoSuperResolution，否则两处会各写各的偏好。
    Friend Function 视频超分辨率可用() As Boolean
        Return If(视频超分辨率控制器?.可用, False)
    End Function

    Friend Function 视频超分辨率已启用() As Boolean
        Return 视频超分辨率控制器 IsNot Nothing AndAlso 视频超分辨率控制器.已启用
    End Function

    Friend Sub 应用视频超分辨率设置(开启 As Boolean)
        视频超分辨率控制器?.设置为(开启)
    End Sub

    Friend Sub 重新探测视频超分辨率()
        视频超分辨率控制器?.重新探测()
    End Sub

    Friend Function 读取视频超分辨率状态() As String
        Return 视频超分辨率控制器?.刷新状态()
    End Function

    ' ── 设置页 → 视频超分辨率 页内 自动 HDR 区的后端 ────────────────────────
    ' 与 VSR 同规矩：原生调用与"新会话重放偏好"都留在 播放器视频自动HDR控制器 里，
    ' 这里只做转发；设置页不许自己再发一次 FFF3FP_SetVideoAutoHdr。
    Friend Function 视频自动HDR可用() As Boolean
        Return If(视频自动HDR控制器?.可用, False)
    End Function

    Friend Function 视频自动HDR已启用() As Boolean
        Return 视频自动HDR控制器 IsNot Nothing AndAlso 视频自动HDR控制器.已启用
    End Function

    Friend Sub 应用视频自动HDR设置(开启 As Boolean)
        视频自动HDR控制器?.设置为(开启)
    End Sub

    Friend Sub 重新探测视频自动HDR()
        视频自动HDR控制器?.重新探测()
    End Sub

    Friend Function 读取视频自动HDR状态() As String
        Return 视频自动HDR控制器?.刷新状态()
    End Function

    Friend Sub 应用歌词设置()
        歌词图层呈现器?.使图层失效()
    End Sub

    Private Function 创建歌词呈现设置() As 歌词呈现设置
        Return New 歌词呈现设置(20.0F,
            If(设置.实例对象.渲染封面图毛玻璃背景, 5, 0), 4, &H78000000UI,
            40.0F, 60.0F, 20.0F, 0.0F, 7.5F)
    End Function

    Private Sub 更新弹幕按钮状态()
        MB_弹幕开关.ForeColor = If(设置.实例对象.弹幕已启用,
                                  Color.FromArgb(251, 114, 153), Color.Silver)
    End Sub


    ''' <summary>打开设置窗口并直接定位到「AI 字幕」页（「AI 字幕设置…」菜单项用）。
    ''' 它在设置窗口里是一个独立分类，位于分类列表最末。</summary>
    Friend Sub 打开Ai字幕设置()
        If 设置窗口 Is Nothing OrElse 设置窗口.IsDisposed Then 设置窗口 = New Form设置()
        设置窗口.显示Ai字幕页()
    End Sub

    Private Sub 更新弹幕按钮可见性()
        Dim 当前弹幕 = 播放控制器?.当前弹幕
        Dim 有可用弹幕 = 当前弹幕 IsNot Nothing AndAlso 当前弹幕.数量 > 0
        MB_弹幕开关.Visible = 有可用弹幕
        JEC_弹幕开关前面的空白占位.Visible = 有可用弹幕
    End Sub

    Private Sub MB_弹幕开关_Click(sender As Object, e As EventArgs) Handles MB_弹幕开关.Click
        设置.实例对象.弹幕已启用 = Not 设置.实例对象.弹幕已启用
        弹幕图层呈现器?.使图层失效()
        更新弹幕按钮状态()
    End Sub

    Friend Sub 设置窗口应用字体(fontName As String)
        界面呈现器?.更新字体()
        信息图层呈现器?.应用全局字体(fontName)
        流选择器?.应用全局字体(fontName)
        画面菜单控制器?.应用全局字体(fontName)
        设置窗口?.应用字体(fontName)
        播放列表窗口?.应用字体(fontName)
    End Sub

    Friend Sub 应用设置窗口玻璃背景(启用 As Boolean)
        设置窗口?.应用玻璃背景(启用)
    End Sub

    Private Sub 播放控制器_外部歌词已加载(sender As Object, e As 播放器歌词事件参数)
        If 正在关闭 Then Return
        歌词图层呈现器?.使图层失效()
        信息图层呈现器?.显示操作信息(
            $"已加载 {e.条目数} 组 LRC 歌词 · {Path.GetFileName(e.路径)}", &HFF55E7EAUI)
    End Sub

    Private Sub 界面呈现器_请求跳转到关键帧(sender As Object, e As 播放器跳转请求事件参数)
        播放控制器.跳转到关键帧(e.位置)
    End Sub

    Private Sub 界面呈现器_请求跳转到位置(sender As Object, e As 播放器跳转请求事件参数)
        播放控制器.跳转到位置(e.位置)
    End Sub

    Private Sub 界面呈现器_音量已变更(sender As Object, e As 播放器音量事件参数)
        设置.实例对象.音量百分比 = 界面呈现器.音量百分比
        播放控制器.设置音量(e.音量)
        信息图层呈现器?.显示操作信息($"音量 {界面呈现器.音量百分比}%", &HFFF0D35DUI, "音量")
    End Sub

    Private Sub MB_播放和暂停_Click(sender As Object, e As EventArgs) Handles MB_播放和暂停.Click
        播放控制器.切换播放暂停()
    End Sub

    Private Sub MB_停止_Click(sender As Object, e As EventArgs) Handles MB_停止.Click
        图片浏览控制器?.关闭图片模式()
        ' 铁律：停 AI 字幕管道必须在句柄销毁之前（播放控制器.停止 会释放会话）。
        AI字幕控制器?.停止()
        播放控制器.停止()
        当前弹幕路径 = String.Empty
        更新弹幕按钮可见性()
        播放列表窗口?.更新正在播放项()
        Text = "FFF.Player"
        界面呈现器.清除媒体()
        关闭系统媒体卡片()
    End Sub

    Private Sub MB_倒退或上一个_MouseClick(sender As Object, e As MouseEventArgs) Handles MB_倒退或上一个.MouseClick
        Select Case e.Button
            Case MouseButtons.Left
                If 图片浏览控制器 IsNot Nothing AndAlso 图片浏览控制器.图片模式已启用 Then
                    播放相邻项目(-1)
                Else
                    播放控制器.相对跳转(-跳转秒数)
                End If
            Case MouseButtons.Right : 播放相邻项目(-1)
        End Select
    End Sub

    Private Sub MB_快进或下一个_MouseClick(sender As Object, e As MouseEventArgs) Handles MB_快进或下一个.MouseClick
        Select Case e.Button
            Case MouseButtons.Left
                If 图片浏览控制器 IsNot Nothing AndAlso 图片浏览控制器.图片模式已启用 Then
                    播放相邻项目(1)
                Else
                    播放控制器.相对跳转(跳转秒数)
                End If
            Case MouseButtons.Right : 播放相邻项目(1)
        End Select
    End Sub

    Private Sub 播放相邻项目(方向 As Integer)
        Dim 项目 = 播放列表数据.移动到相邻项目(方向)
        If 项目 IsNot Nothing Then
            播放列表数据.取消自动扫描()
            播放控制器.打开媒体(项目.路径, 从播放列表:=True)
        End If
    End Sub

    Private Sub MB_软件解码或硬件解码_Click(sender As Object, e As EventArgs) Handles MB_软件解码或硬件解码.Click
        If 图片浏览控制器 IsNot Nothing AndAlso 图片浏览控制器.图片模式已启用 Then
            If Not 播放控制器.当前媒体允许切换解码器 Then
                信息图层呈现器?.显示操作信息("此图片不支持 GPU 解码，已锁定 CPU 解码。", &HFFF0D35DUI, "解码")
                Return
            End If
            ' 可硬解静图（AVIF/HEIC 等）：放行，走下方正常切换；TDR 风暴由
            ' RecoverVideoDevice 的 5 次/20 秒风暴防护兜底。
        End If
        If Not String.IsNullOrEmpty(播放控制器.切换解码器()) Then
            设置.实例对象.解码方式 = CInt(播放控制器.解码器偏好)
        End If
    End Sub

    Private Sub MB_HDR模式_Click(sender As Object, e As EventArgs) Handles MB_HDR模式.Click
        已跳过HDR强制确认 = False
        播放控制器.切换HDR模式()
    End Sub

    Private Sub MB_GainMap切换_Click(sender As Object, e As EventArgs) Handles MB_GainMap切换.Click
        ' 控制器只在原生 setter 成功后才翻转镜像；失败时镜像保持旧值。
        If 播放控制器.切换GainMap() Then
            信息图层呈现器?.显示操作信息(
                If(播放控制器.GainMap已启用, "已切到 GainMap 施加画面", "已切到原始底图"),
                &HFF69DF8BUI, "GainMap")
        Else
            ' 非静图 / 无可用底图 / 内核无此导出：不改开关态，下一轮刷新自动收敛回原生实际状态。
            信息图层呈现器?.显示操作信息("当前无法在 GainMap 与原始底图之间切换", &HFFF0D35DUI, "GainMap")
        End If
        界面呈现器?.刷新()
    End Sub

    Private Sub Form1_DpiChanged(sender As Object, e As DpiChangedEventArgs) Handles Me.DpiChanged
        界面呈现器?.更新Dpi()
        ' DPI 改变后 chrome 尺寸变化；内容区仍要按物理像素重算。
        窗口布局控制器?.重新应用内容尺寸()
    End Sub

    Private Shared Function 解析视频打开尺寸策略(策略 As 视频打开尺寸策略?) As 视频打开尺寸策略
        Dim 选择 = 策略.GetValueOrDefault()
        If 选择 <> 视频打开尺寸策略.跟随界面设置 Then Return 选择
        Return If(设置.实例对象.内容原始尺寸模式, 视频打开尺寸策略.内容原始尺寸, 视频打开尺寸策略.保持当前尺寸)
    End Function

    Friend Sub 应用内容尺寸模式设置()
        If 正在关闭 Then Return
        窗口布局控制器?.设置内容尺寸模式(解析视频打开尺寸策略(当前视频打开尺寸策略) = 视频打开尺寸策略.内容原始尺寸)
    End Sub

    Protected Overrides Function ProcessDialogKey(keyData As Keys) As Boolean
        If 播放控制器 Is Nothing OrElse Not 窗口当前有焦点() Then Return MyBase.ProcessDialogKey(keyData)
        If 光盘控制器 IsNot Nothing AndAlso 光盘控制器.处理按键(keyData) Then Return True
        If 图片浏览控制器 IsNot Nothing AndAlso 图片浏览控制器.处理缩放快捷键(keyData) Then Return True
        If keyData = Keys.Tab AndAlso Not 正在关闭 Then
            切换媒体信息层()
            Return True
        End If
        If 处理方向键快捷键(keyData) Then Return True
        Return MyBase.ProcessDialogKey(keyData)
    End Function

    Protected Overrides Function ProcessCmdKey(ByRef msg As Message, keyData As Keys) As Boolean
        If 播放控制器 Is Nothing OrElse Not 窗口当前有焦点() Then Return MyBase.ProcessCmdKey(msg, keyData)
        If 光盘控制器 IsNot Nothing AndAlso 光盘控制器.处理按键(keyData) Then Return True
        If 图片浏览控制器 IsNot Nothing AndAlso 图片浏览控制器.处理缩放快捷键(keyData) Then Return True
        If 处理方向键快捷键(keyData) Then Return True
        Select Case keyData
            Case Keys.Control Or Keys.O
                MB_打开文件_Click(MB_打开文件, EventArgs.Empty)
            Case Keys.Space
                播放控制器.切换播放暂停()
            Case Keys.MediaPlayPause, Keys.MediaStop,
                 Keys.MediaNextTrack, Keys.MediaPreviousTrack
                ' 同 WndProc：卡片启用后由 SMTC 统一接管，避免同一次按键重复执行。
                If 系统媒体卡已注册 Then Return True
                Return 处理多媒体按键(keyData)
            Case Keys.M
                播放控制器.切换静音()
                信息图层呈现器?.显示操作信息(If(播放控制器.静音,
                    "已静音", $"音量 {界面呈现器.音量百分比}%"), &HFFF0D35DUI, "音量")
            Case Keys.R, Keys.Shift Or Keys.R
                ' 手动旋转：R = 顺时针 90°，Shift+R = 逆时针 90°（Shift 含在 keyData 里）。
                ' 源的自动转正由内核在打开时套用，这里是在其之上再做用户调整。
                If 视图旋转控制器 Is Nothing Then Return MyBase.ProcessCmdKey(msg, keyData)
                视图旋转控制器.旋转(顺时针:=(keyData And Keys.Shift) <> Keys.Shift)
            Case Keys.F11, Keys.Alt Or Keys.Enter
                ThisIsYourWindow1.ToggleFullScreen(Me)
            Case Keys.Escape
                If Not ThisIsYourWindow1.IsFullScreen(Me) Then Return MyBase.ProcessCmdKey(msg, keyData)
                ThisIsYourWindow1.ExitFullScreen(Me)
            Case Keys.S
                MB_停止_Click(MB_停止, EventArgs.Empty)
            Case Keys.PageUp
                播放相邻项目(-1)
            Case Keys.PageDown
                播放相邻项目(1)
            Case Else
                Return MyBase.ProcessCmdKey(msg, keyData)
        End Select
        Return True
    End Function

    Private Function 窗口当前有焦点() As Boolean
        Return Not 正在关闭 AndAlso ContainsFocus AndAlso Form.ActiveForm Is Me
    End Function

    Private Function 处理多媒体按键(按键 As Keys) As Boolean
        Select Case 按键
            Case Keys.MediaPlayPause
                Return 处理多媒体命令(多媒体操作.播放暂停)
            Case Keys.MediaStop
                Return 处理多媒体命令(多媒体操作.停止)
            Case Keys.MediaNextTrack
                Return 处理多媒体命令(多媒体操作.下一项)
            Case Keys.MediaPreviousTrack
                Return 处理多媒体命令(多媒体操作.上一项)
            Case Else
                Return False
        End Select
    End Function

    Private Function 处理多媒体命令(命令 As 多媒体操作) As Boolean
        If 播放控制器 Is Nothing Then Return False
        Select Case 命令
            Case 多媒体操作.下一项
                播放相邻项目(1)
            Case 多媒体操作.上一项
                播放相邻项目(-1)
            Case 多媒体操作.停止
                MB_停止_Click(MB_停止, EventArgs.Empty)
            Case 多媒体操作.播放暂停
                播放控制器?.切换播放暂停()
            Case 多媒体操作.播放
                If 播放控制器?.安全读取快照()?.状态 <> 播放状态.正在播放 Then
                    播放控制器?.切换播放暂停()
                End If
            Case 多媒体操作.暂停
                If 播放控制器?.安全读取快照()?.状态 = 播放状态.正在播放 Then
                    播放控制器?.切换播放暂停()
                End If
            Case 多媒体操作.快进
                播放控制器?.相对跳转(跳转秒数)
            Case 多媒体操作.快退
                播放控制器?.相对跳转(-跳转秒数)
            Case Else
                Return False
        End Select
        Return True
    End Function

    ' ===== 系统媒体面板（SMTC）接线 =====
    ' 设计约束（docs/165/166）：
    '   · 只在首次真正打开音视频时惰性初始化，图片/RAW/动图/光盘/失败一律不建卡片；
    '   · 所有 WinRT 写操作经 系统媒体会话 的 SynchronizationContext 回 UI；
    '   · 系统按钮复用 处理多媒体命令，不另造第二套分发器；
    '   · 时间轴走独立 1 Hz 计时器，复用不了 15 秒进度计时器和 60 Hz 渲染泵。

    Private Function 系统媒体集成已开启() As Boolean
        Try
            If Not 设置.实例对象.启用系统媒体集成 Then Return False
        Catch
            Return False
        End Try
        Return Not String.Equals(Environment.GetEnvironmentVariable("FFF_SMTC"), "0",
                                 StringComparison.OrdinalIgnoreCase)
    End Function

    Private Sub 注册系统媒体卡片(信息 As 媒体信息, 路径 As String)
        If 正在关闭 OrElse 播放控制器 Is Nothing Then Return

        ' 图片（含 RAW/动图）、光盘、无路径、打开失败都不注册；如果之前有卡片，
        ' 主动清掉，避免“上一首的卡片继续显示、按钮却控制不到任何东西”。
        ' 扩展名判断是内核 staticImage 之外的兜底：即使某版内核漏填该字段，
        ' PNG/JPG/RAW 也不该在系统面板留下一个只能“播放”的假媒体卡。
        If 信息 Is Nothing OrElse 信息.是静态图片 OrElse 播放列表.是图片文件(路径) OrElse
            String.IsNullOrWhiteSpace(路径) OrElse 光盘路径.是光盘路径(路径) Then
            关闭系统媒体卡片()
            Return
        End If
        If Not 系统媒体集成已开启() OrElse Not IsHandleCreated Then
            关闭系统媒体卡片()
            Return
        End If

        Dim 签名 = 构建系统媒体签名(信息, 路径)
        If 系统媒体卡已注册 AndAlso String.Equals(签名, 系统媒体上次签名, StringComparison.Ordinal) Then Return

        If 系统媒体 Is Nothing Then
            系统媒体 = New 系统媒体会话(SynchronizationContext.Current,
                AddressOf 处理系统媒体按钮,
                AddressOf 处理系统媒体跳转,
                AddressOf 处理系统媒体倍速)
        End If
        If Not 系统媒体.已启用面板 AndAlso Not 系统媒体.初始化(Handle) Then Return

        系统媒体.发布卡片(
            系统媒体映射.取媒体标识(路径),
            系统媒体映射.取标题(信息, 路径),
            系统媒体映射.取艺术家(信息),
            系统媒体映射.取专辑(信息),
            系统媒体映射.取专辑艺术家(信息),
            系统媒体映射.取轨道号(信息),
            系统媒体映射.映射显示类型(播放控制器.当前媒体是视频),
            播放控制器.播放速度)
        系统媒体上次签名 = 签名
        系统媒体卡已注册 = True
        启动系统媒体心跳()
        刷新系统媒体状态()
    End Sub

    Private Function 构建系统媒体签名(信息 As 媒体信息, 路径 As String) As String
        Return 系统媒体映射.取媒体标识(路径) & "|" &
               系统媒体映射.取标题(信息, 路径) & "|" &
               系统媒体映射.取艺术家(信息) & "|" &
               系统媒体映射.取专辑(信息) & "|" &
               系统媒体映射.取专辑艺术家(信息) & "|" &
               系统媒体映射.取轨道号(信息).ToString() & "|" &
               If(播放控制器.当前媒体是视频, "video", "audio")
    End Function

    ''' <summary>
    ''' 系统媒体卡缩略图：有内嵌封面（纯音频的 attached_pic）时取封面渲染帧；
    ''' 视频没有封面时等首帧真正上屏后再取第一帧。媒体刚打开、视频首帧尚未
    ''' 到达时先清掉上一首的缩略图，绝不让旧画面留在新卡片上。
    ''' </summary>
    Private Sub 尝试发布系统媒体缩略图(首帧已呈现 As Boolean)
        If 正在关闭 OrElse 系统媒体 Is Nothing OrElse Not 系统媒体.已启用面板 OrElse
            Not 系统媒体卡已注册 OrElse 播放控制器 Is Nothing OrElse Not 播放控制器.是否有媒体 Then Return

        Dim 是视频 = 播放控制器.当前媒体是视频
        Dim 有封面 = 播放控制器.当前音乐有封面
        If Not 是视频 AndAlso Not 有封面 Then
            系统媒体.设置缩略图(Array.Empty(Of Byte)())
            Return
        End If
        If 是视频 AndAlso Not 首帧已呈现 Then
            ' 视频 Open 完成时首帧可能还没上屏；此刻读交换链会读到上一首的残帧。
            系统媒体.设置缩略图(Array.Empty(Of Byte)())
            Return
        End If

        Dim 帧 As Bitmap = Nothing
        Try
            帧 = 播放控制器.读取缩略图帧()
            If 帧 Is Nothing Then
                系统媒体.设置缩略图(Array.Empty(Of Byte)())
                Return
            End If
            系统媒体.设置缩略图(系统媒体缩略图.编码PNG(帧))
        Catch ex As Exception
        Finally
            帧?.Dispose()
        End Try
    End Sub

    Private Sub 播放控制器_首帧呈现(sender As Object, e As 首帧呈现事件参数)
        If 正在关闭 OrElse Not 系统媒体卡已注册 Then Return
        尝试发布系统媒体缩略图(首帧已呈现:=True)
    End Sub

    ''' <summary>设置页切换“显示系统媒体控制”后立即生效，不等下一次打开媒体。</summary>
    Friend Sub 应用系统媒体设置()
        If 正在关闭 Then Return
        If Not 设置.实例对象.启用系统媒体集成 Then
            关闭系统媒体卡片()
            Return
        End If
        If 播放控制器 Is Nothing OrElse Not 播放控制器.是否有媒体 Then Return
        注册系统媒体卡片(播放控制器.安全读取媒体信息(), 播放控制器.当前媒体路径)
        尝试发布系统媒体缩略图(首帧已呈现:=True)
    End Sub

    Private Sub 关闭系统媒体卡片()
        停止系统媒体心跳()
        系统媒体卡已注册 = False
        系统媒体上次签名 = String.Empty
        If 系统媒体 IsNot Nothing Then 系统媒体.清空卡片()
    End Sub

    Private Sub 关闭系统媒体()
        停止系统媒体心跳()
        If 系统媒体心跳 IsNot Nothing Then
            RemoveHandler 系统媒体心跳.Tick, AddressOf 系统媒体心跳_Tick
            系统媒体心跳.Dispose()
            系统媒体心跳 = Nothing
        End If
        系统媒体卡已注册 = False
        系统媒体上次签名 = String.Empty
        If 系统媒体 IsNot Nothing Then
            Try
                系统媒体.Dispose()
            Catch ex As Exception
            End Try
            系统媒体 = Nothing
        End If
    End Sub

    Private Sub 启动系统媒体心跳()
        If 正在关闭 OrElse Not 系统媒体卡已注册 Then Return
        If 系统媒体心跳 Is Nothing Then
            系统媒体心跳 = 创建UI计时器(1000)
            AddHandler 系统媒体心跳.Tick, AddressOf 系统媒体心跳_Tick
        End If
        If Not 系统媒体心跳.IsRunning Then 系统媒体心跳.Start()
    End Sub

    Private Sub 停止系统媒体心跳()
        If 系统媒体心跳 IsNot Nothing Then 系统媒体心跳.Stop()
    End Sub

    Private Sub 系统媒体心跳_Tick(sender As Object, e As EventArgs)
        If 正在关闭 OrElse Not ReferenceEquals(sender, 系统媒体心跳) OrElse Not 系统媒体心跳.IsRunning Then Return
        If 正在关闭 OrElse Not 系统媒体卡已注册 OrElse 系统媒体 Is Nothing Then
            停止系统媒体心跳()
            Return
        End If
        Dim 快照 = 播放控制器?.安全读取快照()
        If 快照 Is Nothing OrElse 快照.状态 <> 播放状态.正在播放 OrElse
            播放控制器.是否正在切换 Then
            停止系统媒体心跳()
            Return
        End If
        Try
            系统媒体.发布时间轴和倍速(构建系统媒体时间轴(快照), 播放控制器.播放速度)
        Catch ex As Exception
        End Try
    End Sub

    Private Sub 刷新系统媒体状态()
        If 正在关闭 OrElse 系统媒体 Is Nothing OrElse Not 系统媒体卡已注册 Then Return
        Dim 快照 = 播放控制器?.安全读取快照()
        If 快照 Is Nothing Then
            ' 没有快照通常意味着会话已释放；清卡片并把注册标志复位，恢复旧的媒体键路径。
            关闭系统媒体卡片()
            Return
        End If

        Dim 有媒体 = 播放控制器.是否有媒体
        If Not 有媒体 Then
            关闭系统媒体卡片()
            Return
        End If
        Dim 状态 = 系统媒体映射.映射播放状态(
            快照.状态, 有媒体, 播放列表数据.播放结束后是否有下一项())
        系统媒体.发布状态(状态)
        系统媒体.设置按钮可用性(
            可播放:=有媒体 AndAlso 快照.状态 <> 播放状态.正在播放 AndAlso
                快照.状态 <> 播放状态.正在打开,
            可暂停:=快照.状态 = 播放状态.正在播放,
            可停止:=有媒体,
            可跳转:=有媒体,
            可下一曲:=播放列表数据.是否存在相邻项目(1),
            可上一曲:=播放列表数据.是否存在相邻项目(-1))

        Dim 时间轴 = 构建系统媒体时间轴(快照)
        If 状态 = 系统媒体播放状态.正在播放 AndAlso Not 播放控制器.是否正在切换 Then
            启动系统媒体心跳()
            系统媒体.发布时间轴和倍速(时间轴, 播放控制器.播放速度)
        Else
            停止系统媒体心跳()
            系统媒体.发布时间轴(时间轴)
        End If
    End Sub

    Private Sub 发布系统媒体状态(状态 As 系统媒体播放状态)
        If 系统媒体 IsNot Nothing AndAlso 系统媒体卡已注册 Then 系统媒体.发布状态(状态)
    End Sub

    Private Function 构建系统媒体时间轴(快照 As 播放器快照) As 系统媒体时间轴
        Dim 终点 = If(快照.已知总时长 AndAlso 快照.总时长 > TimeSpan.Zero,
                      快照.总时长, TimeSpan.Zero)
        Dim 位置 = 快照.播放位置
        If 位置 < TimeSpan.Zero Then 位置 = TimeSpan.Zero
        If 终点 > TimeSpan.Zero AndAlso 位置 > 终点 Then 位置 = 终点
        Return New 系统媒体时间轴 With {
            .StartTime = TimeSpan.Zero,
            .EndTime = 终点,
            .Position = 位置,
            .MinSeekTime = TimeSpan.Zero,
            .MaxSeekTime = 终点
        }
    End Function

    ''' <summary>系统按钮 → 现有 处理多媒体命令；WinRT 事件不在 UI 线程时先封送。</summary>
    Private Function 处理系统媒体按钮(按钮 As 系统媒体按钮) As Boolean
        If 正在关闭 Then Return False
        If InvokeRequired Then
            Try
                BeginInvoke(New Action(Of 系统媒体按钮)(AddressOf 处理系统媒体按钮异步), 按钮)
                Return True
            Catch
                Return False
            End Try
        End If

        ' 按钮 → 命令名 的映射只在 系统媒体映射.映射按钮到命令名 维护一份（测试据此断言
        ' 每个按钮都有处理器）；这里再把命令名落到本窗体的私有多媒体操作枚举。
        Dim 命令名 = 系统媒体映射.映射按钮到命令名(按钮)
        If 命令名.Length = 0 Then Return False
        Dim 命令 As 多媒体操作
        Select Case 命令名
            Case "play" : 命令 = 多媒体操作.播放
            Case "pause" : 命令 = 多媒体操作.暂停
            Case "stop" : 命令 = 多媒体操作.停止
            Case "fastforward" : 命令 = 多媒体操作.快进
            Case "rewind" : 命令 = 多媒体操作.快退
            Case "next" : 命令 = 多媒体操作.下一项
            Case "previous" : 命令 = 多媒体操作.上一项
            Case Else : Return False
        End Select

        Try
            Dim 已处理 = 处理多媒体命令(命令)
            If 已处理 Then 刷新系统媒体状态()
            Return 已处理
        Catch ex As Exception
            Return False
        End Try
    End Function

    Private Sub 处理系统媒体按钮异步(按钮 As 系统媒体按钮)
        处理系统媒体按钮(按钮)
    End Sub

    Private Function 处理系统媒体跳转(位置 As TimeSpan) As Boolean
        If 正在关闭 Then Return False
        If InvokeRequired Then
            Try
                BeginInvoke(New Action(Of TimeSpan)(AddressOf 处理系统媒体跳转异步), 位置)
                Return True
            Catch
                Return False
            End Try
        End If
        If 播放控制器 Is Nothing OrElse Not 播放控制器.是否有媒体 OrElse
            播放控制器.是否正在切换 OrElse 位置 < TimeSpan.Zero Then Return False
        Try
            播放控制器.跳转到位置(位置)
            刷新系统媒体状态()
            Return True
        Catch ex As Exception
            Return False
        End Try
    End Function

    Private Sub 处理系统媒体跳转异步(位置 As TimeSpan)
        处理系统媒体跳转(位置)
    End Sub

    Private Function 处理系统媒体倍速(倍速 As Double) As Boolean
        If 正在关闭 Then Return False
        If InvokeRequired Then
            Try
                BeginInvoke(New Action(Of Double)(AddressOf 处理系统媒体倍速异步), 倍速)
                Return True
            Catch
                Return False
            End Try
        End If
        If 播放控制器 Is Nothing OrElse Not 播放控制器.是否有媒体 OrElse
            播放控制器.是否正在切换 Then Return False
        If Not Double.IsFinite(倍速) OrElse 倍速 < 0.1R OrElse 倍速 > 5.0R Then Return False
        Try
            播放控制器.设置播放速度(倍速)
            If 系统媒体 IsNot Nothing AndAlso 系统媒体卡已注册 Then
                系统媒体.发布倍速(播放控制器.播放速度)
            End If
            Return True
        Catch ex As Exception
            Return False
        End Try
    End Function

    Private Sub 处理系统媒体倍速异步(倍速 As Double)
        处理系统媒体倍速(倍速)
    End Sub

    Private Sub 播放控制器_播放速度已变化(sender As Object, e As EventArgs)
        If 正在关闭 OrElse 系统媒体 Is Nothing OrElse Not 系统媒体卡已注册 Then Return
        Try
            系统媒体.发布倍速(播放控制器.播放速度)
        Catch ex As Exception
        End Try
    End Sub

    Private Sub 画面控件_Ctrl滚轮(sender As Object, e As HandledMouseEventArgs)
        If Not 窗口当前有焦点() Then Return
        Dim 滚轮格数 = e.Delta \ 120
        If 滚轮格数 = 0 Then Return
        If 信息图层呈现器 IsNot Nothing AndAlso 信息图层呈现器.调试信息可见 Then
            信息图层呈现器.调整临时字号(滚轮格数)
            e.Handled = True
            Return
        End If
        If Not 设置.实例对象.启用歌词支持 OrElse 播放控制器?.当前歌词 Is Nothing Then Return
        Dim 快照 = 播放控制器.安全读取快照()
        If 快照 Is Nothing OrElse 播放控制器.当前媒体是视频 OrElse 快照.当前音频流 < 0 OrElse
            播放控制器.当前歌词.条目.Count = 0 Then Return
        歌词图层呈现器?.调整临时字号(滚轮格数)
        e.Handled = True
    End Sub

    Private Function 处理方向键快捷键(keyData As Keys) As Boolean
        If 正在关闭 Then Return False
        Dim 快捷键事件参数 As New KeyEventArgs(keyData)
        RaiseEvent 方向键快捷键已请求(Me, 快捷键事件参数)
        If 快捷键事件参数.Handled Then Return True
        Dim 按键 = keyData And Keys.KeyCode
        Dim 修饰键 = keyData And Keys.Modifiers
        Select Case 按键
            Case Keys.Left, Keys.Right
                If 修饰键 <> Keys.None Then Return False
                Dim 方向 = If(按键 = Keys.Left, -1, 1)
                播放控制器.相对跳转(方向 * 跳转秒数)
            Case Keys.Up, Keys.Down
                If 修饰键 <> Keys.None Then Return False
                Dim 增量 = If(按键 = Keys.Up, 5, -5)
                界面呈现器.调整音量(增量)
            Case Else
                Return False
        End Select
        Return True
    End Function

    Private Sub MB_播放列表_Click(sender As Object, e As EventArgs) Handles MB_播放列表.Click
        If 正在关闭 Then Return
        If 播放列表窗口 Is Nothing OrElse 播放列表窗口.IsDisposed Then
            播放列表窗口 = New Form播放列表()
            播放列表窗口.连接(播放列表数据, AddressOf 播放列表请求播放,
                         Function() If(播放控制器?.当前媒体路径, String.Empty))
        End If
        播放列表窗口.显示窗口(Me)
    End Sub

    Private Sub 播放列表请求播放(索引 As Integer)
        If 正在关闭 OrElse 索引 < 0 OrElse 索引 >= 播放列表数据.数量 Then Return
        播放列表数据.取消自动扫描()
        播放列表数据.选择(索引)
        Dim 项目 = 播放列表数据.当前项目
        If 项目 IsNot Nothing Then 播放控制器.打开媒体(项目.路径, 从播放列表:=True)
    End Sub

    Private Sub 播放列表数据_列表变化(sender As Object, e As EventArgs)
        If 正在关闭 Then Return
        If InvokeRequired Then
            BeginInvoke(Sub() 播放列表数据_列表变化(sender, e))
            Return
        End If
        前后预取控制器?.列表变化()
        If String.IsNullOrEmpty(待选中播放列表路径) Then Return
        If 播放列表数据.选择路径(待选中播放列表路径) Then
            待选中播放列表路径 = String.Empty
            播放列表窗口?.更新正在播放项()
        End If
    End Sub

    Private Sub MB_软件设置_Click(sender As Object, e As EventArgs) Handles MB_软件设置.Click
        If 设置窗口 Is Nothing OrElse 设置窗口.IsDisposed Then 设置窗口 = New Form设置()
        设置窗口.显示窗口()
    End Sub


    Private Sub MB_标题栏菜单按钮_Click(sender As Object, e As EventArgs) Handles MB_标题栏菜单按钮.Click
        光盘控制器?.请求扫描光驱()
        MCM_标题栏菜单.Show(MP_DX视频容器, New Point(0, 0))
    End Sub
End Class
