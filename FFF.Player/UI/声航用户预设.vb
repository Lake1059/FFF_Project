Option Strict On
Imports System.IO
Imports System.Text.Json
Imports System.Text.Json.Serialization

''' <summary>3FP 管理的便携式渲染预设。与内置快捷预设及设备 Profile 分开存储。</summary>
Friend NotInheritable Class 声航用户预设存储
    Private Const 最大文件字节 As Long = 65536
    Private Const 当前版本 As Integer = 1
    Private Shared ReadOnly 内置名称 As New HashSet(Of String)(StringComparer.OrdinalIgnoreCase) From {
        "直通", "电影", "音乐", "夜间", "耳机"}
    Private Shared ReadOnly JSON选项 As New JsonSerializerOptions With {
        .WriteIndented = True,
        .AllowDuplicateProperties = False,
        .UnmappedMemberHandling = JsonUnmappedMemberHandling.Disallow,
        .AllowTrailingCommas = False,
        .ReadCommentHandling = JsonCommentHandling.Disallow
    }
    Private ReadOnly 根目录 As String

    Friend Sub New(Optional 根目录值 As String = Nothing)
        If String.IsNullOrWhiteSpace(根目录值) Then
            根目录值 = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
                "3FP", "Soundscape", "Presets")
        End If
        根目录 = Path.GetFullPath(根目录值)
    End Sub

    Friend Function ListNames() As IReadOnlyList(Of String)
        Try
            If Not Directory.Exists(根目录) Then Return Array.Empty(Of String)()
            Return Directory.EnumerateFiles(根目录, "*.json", SearchOption.TopDirectoryOnly).
                Select(Function(path) System.IO.Path.GetFileNameWithoutExtension(path)).
                Where(Function(name) 合法名称(name)).
                OrderBy(Function(name) name, StringComparer.CurrentCultureIgnoreCase).ToArray()
        Catch ex As IOException
            Return Array.Empty(Of String)()
        Catch ex As UnauthorizedAccessException
            Return Array.Empty(Of String)()
        End Try
    End Function

    Friend Function TryLoad(name As String, ByRef config As 声航渲染配置) As Boolean
        config = Nothing
        Dim path = 路径(name)
        If path Is Nothing Then Return False
        Try
            If (File.GetAttributes(path) And FileAttributes.ReparsePoint) <> 0 Then Return False
            Dim json As String
            Using stream As New FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read)
                If stream.Length <= 0 OrElse stream.Length > 最大文件字节 Then Return False
                Dim bytes(CInt(stream.Length) - 1) As Byte
                stream.ReadExactly(bytes)
                json = System.Text.Encoding.UTF8.GetString(bytes)
            End Using
            Using document = JsonDocument.Parse(json)
                Dim root = document.RootElement
                Dim configNode, versionNode As JsonElement
                If root.ValueKind <> JsonValueKind.Object OrElse root.EnumerateObject().Count() <> 2 OrElse
                    Not root.TryGetProperty("Version", versionNode) OrElse versionNode.ValueKind <> JsonValueKind.Number Then Return False
                If Not root.TryGetProperty("Config", configNode) OrElse configNode.ValueKind <> JsonValueKind.Object OrElse
                    configNode.EnumerateObject().Count() <> GetType(预设配置DTO).GetProperties().Length Then Return False
            End Using
            Dim dto = JsonSerializer.Deserialize(Of 预设DTO)(json, JSON选项)
            If dto Is Nothing OrElse dto.Version <> 当前版本 OrElse dto.Config Is Nothing Then Return False
            Dim 值 = dto.Config.转配置()
            Dim 规范 = 值.已规范化()
            If Not 值.近似等于(规范) Then Return False
            config = 规范
            Return True
        Catch ex As Exception When TypeOf ex Is IOException OrElse TypeOf ex Is UnauthorizedAccessException OrElse
                                   TypeOf ex Is JsonException OrElse TypeOf ex Is ArgumentException
            Return False
        End Try
    End Function

    Friend Function TrySave(name As String, config As 声航渲染配置, ByRef errorMessage As String) As Boolean
        errorMessage = String.Empty
        Dim path = 路径(name)
        If path Is Nothing Then
            errorMessage = "名称无效或与内置预设重名。"
            Return False
        End If
        If config Is Nothing Then
            errorMessage = "没有可保存的渲染配置。"
            Return False
        End If
        Dim normalized = config.已规范化()
        If Not config.近似等于(normalized) Then
            errorMessage = "渲染配置含有无效数值或超出有效范围。"
            Return False
        End If
        Try
            Directory.CreateDirectory(根目录)
            Dim json = JsonSerializer.Serialize(New 预设DTO With {
                .Version = 当前版本,
                .Config = 预设配置DTO.从配置(normalized)
            }, JSON选项)
            If System.Text.Encoding.UTF8.GetByteCount(json) > 最大文件字节 Then
                errorMessage = "预设文件超过大小限制。"
                Return False
            End If
            Dim 临时 = System.IO.Path.Combine(根目录, ".tmp-" & Guid.NewGuid().ToString("N") & ".json")
            Try
                File.WriteAllText(临时, json, New System.Text.UTF8Encoding(False))
                File.Move(临时, path, True)
            Finally
                If File.Exists(临时) Then File.Delete(临时)
            End Try
            Return True
        Catch ex As Exception When TypeOf ex Is IOException OrElse TypeOf ex Is UnauthorizedAccessException OrElse
                                   TypeOf ex Is ArgumentException OrElse TypeOf ex Is NotSupportedException OrElse
                                   TypeOf ex Is JsonException
            errorMessage = ex.Message
            Return False
        End Try
    End Function

    Friend Function TryDelete(name As String, ByRef errorMessage As String) As Boolean
        errorMessage = String.Empty
        Dim path = 路径(name)
        If path Is Nothing Then
            errorMessage = "名称无效或与内置预设重名。"
            Return False
        End If
        Try
            If Not File.Exists(path) Then
                errorMessage = "预设不存在。"
                Return False
            End If
            File.Delete(path)
            Return True
        Catch ex As Exception When TypeOf ex Is IOException OrElse TypeOf ex Is UnauthorizedAccessException
            errorMessage = ex.Message
            Return False
        End Try
    End Function

    Private Function 路径(name As String) As String
        If Not 合法名称(name) Then Return Nothing
        Return Path.Combine(根目录, name & ".json")
    End Function

    Private Shared Function 合法名称(name As String) As Boolean
        If String.IsNullOrWhiteSpace(name) OrElse name.Length > 48 OrElse 内置名称.Contains(name) Then Return False
        If name = "." OrElse name = ".." Then Return False
        Return name.All(Function(c) Char.IsLetterOrDigit(c) OrElse c = " "c OrElse c = "_"c OrElse c = "-"c OrElse c = "("c OrElse c = ")"c) AndAlso
            Not name.EndsWith(" ", StringComparison.Ordinal) AndAlso Not name.EndsWith(".", StringComparison.Ordinal)
    End Function

    Private NotInheritable Class 预设DTO
        Public Property Version As Integer
        Public Property Config As 预设配置DTO
    End Class

    Private NotInheritable Class 预设配置DTO
        Public Property 主增益Db As Single
        Public Property 声床策略 As UInteger
        Public Property HOA最大阶数 As UInteger
        Public Property 单声道检查 As Boolean
        Public Property 对象宽度缩放 As Single
        Public Property 对象扩散缩放 As Single
        Public Property 头宽缩放 As Single
        Public Property 耳高 As Single
        Public Property 双耳时差缩放 As Single
        Public Property 亮度Db As Single
        Public Property 交叉馈送 As Single
        Public Property 低音管理 As Boolean
        Public Property 低音分频Hz As Single
        Public Property 低音增益Db As Single
        Public Property 限幅 As Boolean
        Public Property 限幅阈值Db As Single
        Public Property 限幅释放Ms As Single

        Friend Shared Function 从配置(c As 声航渲染配置) As 预设配置DTO
            Return New 预设配置DTO With {
                .主增益Db = c.主增益Db, .声床策略 = CUInt(c.声床策略), .HOA最大阶数 = c.HOA最大阶数,
                .单声道检查 = c.单声道检查, .对象宽度缩放 = c.对象宽度缩放, .对象扩散缩放 = c.对象扩散缩放,
                .头宽缩放 = c.头宽缩放, .耳高 = c.耳高, .双耳时差缩放 = c.双耳时差缩放,
                .亮度Db = c.亮度Db, .交叉馈送 = c.交叉馈送, .低音管理 = c.低音管理,
                .低音分频Hz = c.低音分频Hz, .低音增益Db = c.低音增益Db, .限幅 = c.限幅,
                .限幅阈值Db = c.限幅阈值Db, .限幅释放Ms = c.限幅释放Ms
            }
        End Function

        Friend Function 转配置() As 声航渲染配置
            Return New 声航渲染配置 With {
                .主增益Db = 主增益Db, .声床策略 = CType(声床策略, 声航声床策略), .HOA最大阶数 = HOA最大阶数,
                .单声道检查 = 单声道检查, .对象宽度缩放 = 对象宽度缩放, .对象扩散缩放 = 对象扩散缩放,
                .头宽缩放 = 头宽缩放, .耳高 = 耳高, .双耳时差缩放 = 双耳时差缩放,
                .亮度Db = 亮度Db, .交叉馈送 = 交叉馈送, .低音管理 = 低音管理,
                .低音分频Hz = 低音分频Hz, .低音增益Db = 低音增益Db, .限幅 = 限幅,
                .限幅阈值Db = 限幅阈值Db, .限幅释放Ms = 限幅释放Ms
            }
        End Function
    End Class
End Class
