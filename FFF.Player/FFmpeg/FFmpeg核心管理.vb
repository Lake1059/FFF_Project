Imports System.Collections.Generic
Imports System.Diagnostics
Imports System.IO
Imports System.Linq
Imports System.Security.Cryptography
Imports System.Text
Imports System.Text.Json

''' <summary>单个编码格式的手动核心解码能力检测结果（可序列化到设置文件缓存）。</summary>
Public NotInheritable Class FFmpeg能力项结果
    Public Property 键 As String = ""
    Public Property 名称 As String = ""
    Public Property 类别 As String = ""
    Public Property 支持 As Boolean
    Public Property 缺失解码器 As Boolean
    Public Property 匹配解码器 As String = ""
End Class

''' <summary>手动指定 FFmpeg 核心的一次全编码解码能力检测记录。</summary>
Public NotInheritable Class FFmpeg能力检测结果
    Public Property 目录 As String = ""
    Public Property 指纹 As String = ""
    Public Property FFmpeg版本 As String = ""
    Public Property ABI匹配 As Boolean
    Public Property 完整 As Boolean
    Public Property 检测时间 As String = ""
    Public Property 视频通过 As Integer
    Public Property 视频总数 As Integer
    Public Property 音频通过 As Integer
    Public Property 音频总数 As Integer
    Public Property 图片通过 As Integer
    Public Property 图片总数 As Integer
    Public Property 项目 As New List(Of FFmpeg能力项结果)()
    Public Property 错误 As String = ""

    Public Function 获取缺失项() As List(Of FFmpeg能力项结果)
        If 项目 Is Nothing Then Return New List(Of FFmpeg能力项结果)()
        Return 项目.Where(Function(项) Not 项.支持).ToList()
    End Function
End Class

Friend NotInheritable Class 运行时信息摘要
    Public Property 目录 As String = ""
    Public Property FFmpeg版本 As String = ""
End Class

Friend NotInheritable Class 启动核心解析结果
    Public Property 目录 As String = ""
    Public Property 手动 As Boolean
    Public Property 错误 As String = ""
    Public Property 检测 As FFmpeg能力检测结果
End Class

''' <summary>
''' 3FP 的 FFmpeg 核心管理：手动指定目录必须经独立探针做全编码解码能力检测；
''' 未手动指定时严格按「同目录（exe 目录）→ 系统环境变量 PATH」解析第一个齐全目录。
''' </summary>
Friend NotInheritable Class FFmpeg核心管理
    Friend Shared ReadOnly 核心文件前缀 As String() = {"avcodec", "avfilter", "avformat", "avutil", "swresample", "swscale"}
    Friend Const 核心来源默认 As String = ""
    Friend Const 核心来源软件同目录 As String = "软件同目录"
    Friend Const 核心来源系统变量 As String = "系统变量"
    Friend Const 核心来源手动目录 As String = "手动目录"
    Private Const 探测超时毫秒 As Integer = 15000
    Private Shared ReadOnly UTF8无BOM As New UTF8Encoding(False)

    ''' <summary>本次启动解析并注入原生层的唯一 FFmpeg 核心目录（空表示未解析成功）。</summary>
    Friend Shared Property 当前启动目录 As String = ""
    Friend Shared Property 当前启动手动 As Boolean = False

    Private Sub New()
    End Sub

    Friend Shared Function 规范核心来源(值 As String) As String
        Select Case If(值, "").Trim()
            Case 核心来源软件同目录 : Return 核心来源软件同目录
            Case 核心来源系统变量 : Return 核心来源系统变量
            Case 核心来源手动目录 : Return 核心来源手动目录
            Case Else : Return 核心来源默认
        End Select
    End Function

    ''' <summary>旧设置没有来源字段：手动目录非空时按手动目录解释，否则为默认自动（同目录 → 系统变量）。</summary>
    Friend Shared Function 获取核心来源(设置对象 As 设置) As String
        If 设置对象 Is Nothing Then Return 核心来源默认
        Dim 来源 = 规范核心来源(设置对象.FFmpeg核心来源)
        If 来源 = 核心来源默认 AndAlso 规范目录(设置对象.FFmpeg手动目录) <> "" Then Return 核心来源手动目录
        Return 来源
    End Function

    Friend Shared Function 收集PATH候选目录() As List(Of String)
        Dim 候选 As New List(Of String)()
        Dim 已添加 As New HashSet(Of String)(StringComparer.OrdinalIgnoreCase)
        For Each 范围 In {EnvironmentVariableTarget.Process, EnvironmentVariableTarget.Machine, EnvironmentVariableTarget.User}
            Dim 值 As String = Nothing
            Try
                值 = Environment.GetEnvironmentVariable("PATH", 范围)
            Catch ex As Exception
            End Try
            If String.IsNullOrWhiteSpace(值) Then Continue For
            For Each 条目 In 值.Split(Path.PathSeparator)
                Dim 规范 = 规范目录(条目.Trim().Trim(""""c))
                If 规范 <> "" AndAlso 已添加.Add(规范) Then 候选.Add(规范)
            Next
        Next
        Return 候选
    End Function

    Friend Shared Function 规范目录(路径 As String) As String
        If String.IsNullOrWhiteSpace(路径) Then Return ""
        Try
            Dim 值 = 路径.Trim().Trim(""""c)
            If 值.Length = 0 Then Return ""
            值 = Environment.ExpandEnvironmentVariables(值)
            Dim 完整 = Path.GetFullPath(值)
            Dim 根 = Path.GetPathRoot(完整)
            If 完整.Length > If(根?.Length, 0) Then
                完整 = 完整.TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar)
            End If
            Return 完整
        Catch ex As Exception
            Return ""
        End Try
    End Function

    Friend Shared Function 是支持的核心文件名(文件名 As String, 前缀 As String) As Boolean
        If String.IsNullOrEmpty(文件名) OrElse
            Not 文件名.EndsWith(".dll", StringComparison.OrdinalIgnoreCase) OrElse
            Not 文件名.StartsWith(前缀, StringComparison.OrdinalIgnoreCase) Then Return False

        Dim 后缀 = 文件名.Substring(前缀.Length, 文件名.Length - 前缀.Length - 4)
        If 后缀.Length = 0 Then Return True
        If Not 后缀.StartsWith("-", StringComparison.Ordinal) OrElse 后缀.Length = 1 Then Return False
        Return 后缀.Skip(1).All(Function(字符) 字符 >= "0"c AndAlso 字符 <= "9"c)
    End Function

    Friend Shared Function 枚举核心文件(目录 As String, 前缀 As String) As String()
        If String.IsNullOrWhiteSpace(目录) OrElse Not Directory.Exists(目录) Then Return Array.Empty(Of String)()
        Try
            Return Directory.EnumerateFiles(目录, 前缀 & "*.dll", SearchOption.TopDirectoryOnly).
                Where(Function(路径) 是支持的核心文件名(Path.GetFileName(路径), 前缀)).
                OrderByDescending(Function(路径) String.Equals(Path.GetFileName(路径), 前缀 & ".dll", StringComparison.OrdinalIgnoreCase)).
                ThenByDescending(Function(路径) Path.GetFileName(路径), StringComparer.OrdinalIgnoreCase).
                ToArray()
        Catch ex As IOException
            Return Array.Empty(Of String)()
        Catch ex As UnauthorizedAccessException
            Return Array.Empty(Of String)()
        End Try
    End Function

    Friend Shared Function 目录核心文件(目录 As String, 前缀 As String) As String
        Dim 文件 = 枚举核心文件(目录, 前缀)
        Return If(文件.Length > 0, 文件(0), "")
    End Function

    Friend Shared Function 缺失核心组件(目录 As String) As List(Of String)
        Dim 缺失 As New List(Of String)()
        For Each 前缀 In 核心文件前缀
            If String.IsNullOrEmpty(目录核心文件(目录, 前缀)) Then 缺失.Add($"{前缀}.dll / {前缀}-数字.dll")
        Next
        Return 缺失
    End Function

    Friend Shared Function 目录具有六件套(目录 As String) As Boolean
        Return 缺失核心组件(目录).Count = 0
    End Function

    Friend Shared Function 计算目录指纹(目录 As String) As String
        Dim 部分 As New List(Of String)()
        For Each 前缀 In 核心文件前缀
            Dim 路径 = 目录核心文件(目录, 前缀)
            If String.IsNullOrEmpty(路径) Then
                部分.Add(前缀 & ":missing")
                Continue For
            End If
            Try
                Dim 信息 As New FileInfo(路径)
                部分.Add($"{前缀}:{信息.Name}:{信息.Length}:{信息.LastWriteTimeUtc.Ticks}")
            Catch ex As Exception
                部分.Add(前缀 & ":error")
            End Try
        Next
        Dim 字节 = UTF8无BOM.GetBytes(String.Join("|", 部分))
        Return Convert.ToHexString(SHA256.HashData(字节)).ToLowerInvariant()
    End Function

    Private Shared Function 全部未支持项() As List(Of FFmpeg能力项结果)
        Return FFmpeg编码能力表.全部.Select(Function(定义) New FFmpeg能力项结果 With {
            .键 = 定义.键, .名称 = 定义.名称, .类别 = 定义.类别, .支持 = False,
            .缺失解码器 = True}).ToList()
    End Function

    Private Shared Sub 统计结果(结果 As FFmpeg能力检测结果)
        结果.视频总数 = 结果.项目.Where(Function(项) 项.类别 = FFmpeg编码能力表.类别视频).Count()
        结果.视频通过 = 结果.项目.Where(Function(项) 项.类别 = FFmpeg编码能力表.类别视频 AndAlso 项.支持).Count()
        结果.音频总数 = 结果.项目.Where(Function(项) 项.类别 = FFmpeg编码能力表.类别音频).Count()
        结果.音频通过 = 结果.项目.Where(Function(项) 项.类别 = FFmpeg编码能力表.类别音频 AndAlso 项.支持).Count()
        结果.图片总数 = 结果.项目.Where(Function(项) 项.类别 = FFmpeg编码能力表.类别图片).Count()
        结果.图片通过 = 结果.项目.Where(Function(项) 项.类别 = FFmpeg编码能力表.类别图片 AndAlso 项.支持).Count()
    End Sub

    Friend Shared Function 检测概要(结果 As FFmpeg能力检测结果) As String
        If 结果 Is Nothing Then Return "尚未检测"
        If Not String.IsNullOrEmpty(结果.错误) Then Return 结果.错误
        Return $"视频 {结果.视频通过}/{结果.视频总数} · 音频 {结果.音频通过}/{结果.音频总数} · 图片 {结果.图片通过}/{结果.图片总数}"
    End Function

    Private Shared Function 查找探针程序() As String
        Dim 候选 As New List(Of String) From {
            Path.Combine(AppContext.BaseDirectory, "FFF.RuntimeProbe.exe")
        }
        Try
            Dim 程序集目录 = Path.GetDirectoryName(GetType(FFmpeg核心管理).Assembly.Location)
            If Not String.IsNullOrWhiteSpace(程序集目录) Then 候选.Add(Path.Combine(程序集目录, "FFF.RuntimeProbe.exe"))
        Catch ex As Exception
        End Try
        Return 候选.FirstOrDefault(Function(路径) File.Exists(路径))
    End Function

    ''' <summary>运行独立探针进程检测指定目录；全格式=False 时仅验证 ABI 与版本（空请求）。</summary>
    Friend Shared Function 运行探针(目录 As String, Optional 全格式 As Boolean = True) As FFmpeg能力检测结果
        Dim 规范 = 规范目录(目录)
        Dim 结果 As New FFmpeg能力检测结果 With {
            .目录 = 规范,
            .指纹 = If(规范 <> "" AndAlso Directory.Exists(规范), 计算目录指纹(规范), ""),
            .检测时间 = DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss")
        }
        If 规范 = "" OrElse Not Directory.Exists(规范) Then
            结果.错误 = "FFmpeg 目录不存在或路径非法：" & If(路径文本(目录), "(空)")
            结果.项目 = 全部未支持项()
            统计结果(结果)
            Return 结果
        End If
        Dim 缺失 = 缺失核心组件(规范)
        If 缺失.Count > 0 Then
            结果.错误 = "FFmpeg 核心文件不完整，缺少：" & String.Join("、", 缺失)
            结果.项目 = 全部未支持项()
            统计结果(结果)
            Return 结果
        End If
        Dim 探针 = 查找探针程序()
        If 探针 Is Nothing Then
            结果.错误 = "缺少能力检测探针 FFF.RuntimeProbe.exe，无法检测手动指定的 FFmpeg 核心。"
            结果.项目 = 全部未支持项()
            统计结果(结果)
            Return 结果
        End If
        Dim 原生路径 = Path.Combine(Path.GetDirectoryName(探针), "FFF.Native.dll")
        If Not File.Exists(原生路径) Then
            结果.错误 = "探针同目录缺少 FFF.Native.dll，无法检测 FFmpeg 核心。"
            结果.项目 = 全部未支持项()
            统计结果(结果)
            Return 结果
        End If

        Dim 请求文本 = If(全格式, FFmpeg编码能力表.创建探针请求(), "")
        Try
            Dim 启动信息 As New ProcessStartInfo With {
                .FileName = 探针,
                .WorkingDirectory = Path.GetDirectoryName(探针),
                .UseShellExecute = False,
                .CreateNoWindow = True,
                .RedirectStandardInput = True,
                .RedirectStandardOutput = True,
                .RedirectStandardError = True
            }
            启动信息.ArgumentList.Add(规范)
            启动信息.ArgumentList.Add(原生路径)
            Using 进程 = Process.Start(启动信息)
                If 进程 Is Nothing Then
                    结果.错误 = "无法启动 FFmpeg 能力检测探针。"
                    Exit Try
                End If
                ' 先异步消费 stdout/stderr，避免 100 项 JSON 超过管道缓冲时与子进程互等。
                Dim 标准输出任务 = 进程.StandardOutput.ReadToEndAsync()
                Dim 标准错误任务 = 进程.StandardError.ReadToEndAsync()
                Dim 发送错误 As String = ""
                Try
                    Dim 请求字节 = UTF8无BOM.GetBytes(请求文本)
                    进程.StandardInput.BaseStream.Write(请求字节, 0, 请求字节.Length)
                    进程.StandardInput.BaseStream.Flush()
                    进程.StandardInput.Close()
                Catch ex As Exception
                    发送错误 = ex.Message
                End Try
                If 发送错误 <> "" Then
                    Try
                        进程.Kill(True)
                    Catch ex As Exception
                    End Try
                    结果.错误 = "无法向 FFmpeg 能力检测探针发送检测请求：" & 发送错误
                    Exit Try
                End If
                If Not 进程.WaitForExit(探测超时毫秒) Then
                    Try
                        进程.Kill(True)
                    Catch ex As Exception
                    End Try
                    结果.错误 = $"FFmpeg 能力检测超时（{探测超时毫秒 / 1000} 秒），已终止探针。"
                    Exit Try
                End If
                Dim 文本 = ""
                Dim 标准错误 = ""
                Try
                    文本 = 标准输出任务.GetAwaiter().GetResult()
                    标准错误 = 标准错误任务.GetAwaiter().GetResult()
                Catch ex As Exception
                End Try
                Dim 退出码 = 进程.ExitCode
                If 退出码 <> 0 Then
                    Dim 探针错误 = 解析探针错误(文本)
                    Dim 说明 = If(探针错误 <> "", 探针错误,
                        $"探针异常退出（退出码 {退出码}）。如果 FFmpeg DLL 主版本不匹配，探针可能因此中止。")
                    If Not String.IsNullOrWhiteSpace(标准错误) Then 说明 &= " " & 标准错误.Trim()
                    结果.错误 = 说明
                    Exit Try
                End If
                If String.IsNullOrWhiteSpace(文本) Then
                    结果.错误 = "FFmpeg 能力检测探针没有返回结果。"
                    Exit Try
                End If
                解析探针输出(结果, 文本, 全格式)
            End Using
        Catch ex As Exception
            结果.错误 = "FFmpeg 能力检测失败：" & ex.Message
        End Try
        If 结果.项目 Is Nothing OrElse 结果.项目.Count = 0 Then 结果.项目 = 全部未支持项()
        统计结果(结果)
        If String.IsNullOrEmpty(结果.错误) AndAlso 全格式 Then
            结果.完整 = 结果.ABI匹配 AndAlso 结果.项目.Count = FFmpeg编码能力表.全部.Count AndAlso
                结果.项目.All(Function(项) 项.支持)
        Else
            结果.完整 = False
        End If
        Return 结果
    End Function

    Private Shared Function 路径文本(路径 As String) As String
        If String.IsNullOrWhiteSpace(路径) Then Return ""
        Return 路径.Trim()
    End Function

    Private Shared Function 解析探针错误(文本 As String) As String
        If String.IsNullOrWhiteSpace(文本) Then Return ""
        Try
            Using 文档 = JsonDocument.Parse(文本)
                Dim 根 = 文档.RootElement
                Dim 错误码 = 读取字符串(根, "error")
                Select Case 错误码
                    Case "" : Return ""
                    Case "ffmpeg_abi_major_mismatch" : Return "FFmpeg 动态库主版本不匹配（ABI 不兼容）。"
                    Case "native_load_failed" : Return "探针无法加载 FFF.Native.dll。"
                    Case "missing_export" : Return "FFF.Native.dll 缺少 FFmpeg 能力检测导出。"
                    Case "set_runtime_directory_failed" : Return "探针无法设置 FFmpeg 核心目录。"
                    Case "request_read_failed" : Return "探针无法读取检测请求文件。"
                    Case "probe_failed" : Return "FFmpeg 能力探测调用失败。"
                    Case Else : Return 错误码
                End Select
            End Using
        Catch ex As Exception
            Return ""
        End Try
    End Function

    Private Shared Function 读取字符串(元素 As JsonElement, 名称 As String) As String
        Dim 值 As JsonElement
        If 元素.TryGetProperty(名称, 值) AndAlso 值.ValueKind = JsonValueKind.String Then
            Return If(值.GetString(), "")
        End If
        Return ""
    End Function

    Private Shared Function 读取布尔(元素 As JsonElement, 名称 As String) As Boolean
        Dim 值 As JsonElement
        If 元素.TryGetProperty(名称, 值) AndAlso (值.ValueKind = JsonValueKind.True OrElse 值.ValueKind = JsonValueKind.False) Then
            Return 值.GetBoolean()
        End If
        Return False
    End Function

    Private Shared Sub 解析探针输出(结果 As FFmpeg能力检测结果, 文本 As String, 全格式 As Boolean)
        Try
            Using 文档 = JsonDocument.Parse(文本)
                Dim 根 = 文档.RootElement
                结果.FFmpeg版本 = 读取字符串(根, "ffmpegVersion")
                结果.ABI匹配 = 读取布尔(根, "ffmpegMajorsMatch")
                Dim 错误码 = 读取字符串(根, "error")
                If Not String.IsNullOrEmpty(错误码) Then
                    结果.错误 = 解析探针错误(文本)
                    If String.IsNullOrEmpty(结果.错误) Then 结果.错误 = 错误码
                    Return
                End If
                If Not 结果.ABI匹配 Then
                    结果.错误 = "FFmpeg 动态库主版本不匹配（ABI 不兼容）。"
                    Return
                End If
                If Not 全格式 Then Return

                Dim 项映射 As New Dictionary(Of String, JsonElement)(StringComparer.OrdinalIgnoreCase)
                Dim 数组 As JsonElement
                If 根.TryGetProperty("items", 数组) AndAlso 数组.ValueKind = JsonValueKind.Array Then
                    For Each 元素 In 数组.EnumerateArray()
                        Dim 键 = 读取字符串(元素, "key")
                        If Not String.IsNullOrEmpty(键) Then 项映射(键) = 元素
                    Next
                End If
                Dim 项目 As New List(Of FFmpeg能力项结果)()
                For Each 定义 In FFmpeg编码能力表.全部
                    If 项映射.ContainsKey(定义.键) Then
                        Dim 元素 = 项映射(定义.键)
                        项目.Add(New FFmpeg能力项结果 With {
                            .键 = 定义.键,
                            .名称 = 定义.名称,
                            .类别 = 定义.类别,
                            .支持 = 读取布尔(元素, "supported"),
                            .缺失解码器 = 读取布尔(元素, "missingDecoder"),
                            .匹配解码器 = 读取字符串(元素, "matchedDecoder")
                        })
                    Else
                        项目.Add(New FFmpeg能力项结果 With {
                            .键 = 定义.键, .名称 = 定义.名称, .类别 = 定义.类别, .支持 = False,
                            .缺失解码器 = True
                        })
                    End If
                Next
                结果.项目 = 项目
            End Using
        Catch ex As Exception
            结果.错误 = "无法解析 FFmpeg 能力检测结果：" & ex.Message
            结果.项目 = 全部未支持项()
        End Try
    End Sub

    Private Shared Function 收集自动候选目录() As List(Of String)
        Dim 候选 As New List(Of String)()
        Dim 已添加 As New HashSet(Of String)(StringComparer.OrdinalIgnoreCase)
        Dim 添加 As Action(Of String) =
            Sub(路径)
                Dim 规范 = 规范目录(路径)
                If 规范 = "" Then Return
                If 已添加.Add(规范) Then 候选.Add(规范)
            End Sub
        ' 同目录：exe 所在目录；开发布局下程序集所在目录也属于同目录候选。
        添加(AppContext.BaseDirectory)
        Try
            Dim 程序集目录 = Path.GetDirectoryName(GetType(FFmpeg核心管理).Assembly.Location)
            If Not String.IsNullOrWhiteSpace(程序集目录) Then 添加(程序集目录)
        Catch ex As Exception
        End Try
        For Each 范围 In {EnvironmentVariableTarget.Process, EnvironmentVariableTarget.Machine, EnvironmentVariableTarget.User}
            Dim 值 As String = Nothing
            Try
                值 = Environment.GetEnvironmentVariable("PATH", 范围)
            Catch ex As Exception
            End Try
            If String.IsNullOrWhiteSpace(值) Then Continue For
            For Each 条目 In 值.Split(Path.PathSeparator)
                添加(条目.Trim().Trim(""""c))
            Next
        Next
        Return 候选
    End Function

    Friend Shared Function 解析自动核心() As 启动核心解析结果
        Dim 失败摘要 As New List(Of String)()
        For Each 目录 In 收集自动候选目录()
            If Not Directory.Exists(目录) Then Continue For
            If Not 目录具有六件套(目录) Then Continue For
            Dim 检测 = 运行探针(目录, 全格式:=False)
            If String.IsNullOrEmpty(检测.错误) AndAlso 检测.ABI匹配 Then
                Return New 启动核心解析结果 With {.目录 = 目录, .手动 = False, .检测 = 检测}
            End If
            Dim 原因 = If(String.IsNullOrEmpty(检测.错误), "ABI 不兼容", 检测.错误)
            失败摘要.Add($"{目录}（{原因}）")
        Next
        Dim 说明 = "未找到完整的 Shared FFmpeg 6 个核心 DLL。请将同一份 Shared FFmpeg 的 DLL 放到程序同目录，或将其目录加入系统环境变量 PATH；也可以在 设置 → FFmpeg 核心 中手动指定。"
        If 失败摘要.Count > 0 Then 说明 &= vbCrLf & "已检查到： " & String.Join("；", 失败摘要.Take(3))
        Return New 启动核心解析结果 With {.手动 = False, .错误 = 说明}
    End Function

    Private Shared Function 解析指定来源目录(目录 As String, 来源说明 As String) As 启动核心解析结果
        If String.IsNullOrEmpty(目录) Then
            Return New 启动核心解析结果 With {.手动 = False, .错误 = $"{来源说明}的 FFmpeg 核心目录路径为空。"}
        End If
        If Not Directory.Exists(目录) Then
            Return New 启动核心解析结果 With {.手动 = False, .目录 = 目录, .错误 = $"{来源说明}的 FFmpeg 核心目录不存在：{目录}"}
        End If
        Dim 缺失 = 缺失核心组件(目录)
        If 缺失.Count > 0 Then
            Return New 启动核心解析结果 With {
                .手动 = False, .目录 = 目录,
                .错误 = $"{来源说明}缺少 FFmpeg 核心组件：{String.Join("、", 缺失)}"}
        End If
        Dim 检测 = 运行探针(目录, 全格式:=False)
        If Not String.IsNullOrEmpty(检测.错误) OrElse Not 检测.ABI匹配 Then
            Dim 原因 = If(String.IsNullOrEmpty(检测.错误), "FFmpeg 动态库主版本不匹配（ABI 不兼容）。", 检测.错误)
            Return New 启动核心解析结果 With {.手动 = False, .目录 = 目录, .检测 = 检测, .错误 = $"{来源说明}无法使用：{原因}"}
        End If
        Return New 启动核心解析结果 With {.手动 = False, .目录 = 目录, .检测 = 检测}
    End Function

    Friend Shared Function 解析软件同目录核心() As 启动核心解析结果
        Dim 目录 = 规范目录(AppContext.BaseDirectory)
        Return 解析指定来源目录(目录, "软件同目录")
    End Function

    ''' <summary>系统变量来源：优先使用绑定条目记录的 PATH 目录；未记录时取 PATH 中第一个六件套且 ABI 匹配的目录。</summary>
    Friend Shared Function 解析系统变量核心(指定目录 As String) As 启动核心解析结果
        Dim 规范 = 规范目录(指定目录)
        If 规范 <> "" Then Return 解析指定来源目录(规范, "系统变量中选定的目录")
        Dim 失败摘要 As New List(Of String)()
        For Each 目录 In 收集PATH候选目录()
            If Not Directory.Exists(目录) Then Continue For
            If Not 目录具有六件套(目录) Then Continue For
            Dim 检测 = 运行探针(目录, 全格式:=False)
            If String.IsNullOrEmpty(检测.错误) AndAlso 检测.ABI匹配 Then
                Return New 启动核心解析结果 With {.目录 = 目录, .手动 = False, .检测 = 检测}
            End If
            Dim 原因 = If(String.IsNullOrEmpty(检测.错误), "ABI 不兼容", 检测.错误)
            失败摘要.Add($"{目录}（{原因}）")
        Next
        Dim 说明 = "未在系统变量 PATH 中找到可用的 Shared FFmpeg 六个核心 DLL。请将 FFmpeg 核心目录加入 PATH，或在设置 → FFmpeg 核心 中选择软件同目录 / 自定义目录。"
        If 失败摘要.Count > 0 Then 说明 &= vbCrLf & "已检查到： " & String.Join("；", 失败摘要.Take(3))
        Return New 启动核心解析结果 With {.手动 = False, .错误 = 说明}
    End Function

    Friend Shared Function 解析启动核心() As 启动核心解析结果
        Dim 设置对象 = 设置.实例对象
        Dim 来源 = 获取核心来源(设置对象)
        Select Case 来源
            Case 核心来源软件同目录
                Return 解析软件同目录核心()
            Case 核心来源系统变量
                Return 解析系统变量核心(设置对象.FFmpeg系统变量目录)
            Case 核心来源默认
                Return 解析自动核心()
        End Select
        Dim 手动目录 = 规范目录(设置对象.FFmpeg手动目录)
        If 手动目录 = "" Then
            Return New 启动核心解析结果 With {.手动 = True, .错误 = "手动指定的 FFmpeg 核心目录为空。"}
        End If

        If Not Directory.Exists(手动目录) Then
            Return New 启动核心解析结果 With {.手动 = True, .目录 = 手动目录, .错误 = "手动指定的 FFmpeg 核心目录不存在：" & 手动目录}
        End If
        Dim 缺失 = 缺失核心组件(手动目录)
        If 缺失.Count > 0 Then
            Return New 启动核心解析结果 With {
                .手动 = True, .目录 = 手动目录,
                .错误 = "手动指定的 FFmpeg 核心目录缺少组件：" & String.Join("、", 缺失)}
        End If

        Dim 记录 = 设置对象.FFmpeg手动核心检测记录
        Dim 指纹 = 计算目录指纹(手动目录)
        Dim 同目录同指纹 = 记录 IsNot Nothing AndAlso
            String.Equals(规范目录(记录.目录), 手动目录, StringComparison.OrdinalIgnoreCase) AndAlso
            String.Equals(记录.指纹, 指纹, StringComparison.OrdinalIgnoreCase) AndAlso
            记录.ABI匹配 AndAlso String.IsNullOrEmpty(记录.错误)
        Dim 可复用 = 同目录同指纹 AndAlso
            记录.项目 IsNot Nothing AndAlso 记录.项目.Count = FFmpeg编码能力表.全部.Count
        If 可复用 Then
            Return New 启动核心解析结果 With {.手动 = True, .目录 = 手动目录, .检测 = 记录}
        End If

        Dim 检测 = 运行探针(手动目录, 全格式:=True)
        检测.目录 = 手动目录
        检测.指纹 = 指纹
        If Not String.IsNullOrEmpty(检测.错误) OrElse Not 检测.ABI匹配 Then
            Return New 启动核心解析结果 With {
                .手动 = True, .目录 = 手动目录, .检测 = 检测,
                .错误 = If(String.IsNullOrEmpty(检测.错误), "FFmpeg 核心 ABI 不兼容。", 检测.错误)}
        End If
        ' 解码能力不完整不阻塞启动，缺少的编码格式保留在检测结果中供设置页和详情窗口展示。
        Return New 启动核心解析结果 With {.手动 = True, .目录 = 手动目录, .检测 = 检测}
    End Function

    Friend Shared Function 读取当前运行时信息() As 运行时信息摘要
        Dim 文本 = 播放器原生接口.读取运行时信息JSON()
        If String.IsNullOrWhiteSpace(文本) Then Return Nothing
        Try
            Using 文档 = JsonDocument.Parse(文本)
                Dim 根 = 文档.RootElement
                Return New 运行时信息摘要 With {
                    .目录 = 读取字符串(根, "runtimeDirectory"),
                    .FFmpeg版本 = 读取字符串(根, "ffmpegVersion")
                }
            End Using
        Catch ex As Exception
            Return Nothing
        End Try
    End Function
End Class
