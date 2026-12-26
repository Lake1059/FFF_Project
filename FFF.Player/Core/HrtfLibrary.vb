Option Strict On
Option Infer On

Imports System.IO
Imports System.Linq
Imports System.Security.Cryptography
Imports System.Text.Json
Imports System.Text.Json.Serialization

Public NotInheritable Class HrtfModel
    Public Property FilePath As String = ""
    Public Property Sha256 As String = ""
    Public Property Source As String = ""

    Public ReadOnly Property Id As String
        Get
            Return If(Sha256.Length = 0, HrtfLibrary.BasicId, Sha256)
        End Get
    End Property

    Public ReadOnly Property Name As String
        Get
            Return If(Id = HrtfLibrary.BasicId, "默认参数模型", Path.GetFileName(FilePath))
        End Get
    End Property

    Public Overrides Function ToString() As String
        Return Name
    End Function
End Class

Public NotInheritable Class HrtfListener
    Public Property Id As String = Guid.NewGuid().ToString("N")
    Public Property Name As String = "默认听者"
    Public Property RecommendedModelId As String = HrtfLibrary.BasicId
    ' 定位测试报告。ABX 复测报告另存 AbxReport，两者互不覆盖。
    Public Property Report As String = ""
    Private _abxReport As String = ""
    ' ABX 只记录可辨性证据，不改变推荐；空值统一归一为空字符串。
    Public Property AbxReport As String
        Get
            Return _abxReport
        End Get
        Set(value As String)
            _abxReport = If(value, "")
        End Set
    End Property
    Public Property Models As New List(Of HrtfModel) From {New HrtfModel()}

    Public Overrides Function ToString() As String
        Return Name
    End Function
End Class

''' <summary>本地听者档案。调用方取得独立快照。仅在原子替换成功后发布新状态。</summary>
Public NotInheritable Class HrtfLibrary
    Public Const BasicId As String = "basic"
    Private Shared ReadOnly Options As New JsonSerializerOptions With {.WriteIndented = True}
    Private ReadOnly _filePath As String
    Private _snapshot As Byte()

    Private NotInheritable Class LibraryData
        Public Property Version As Integer
        Public Property SelectedId As String
        Public Property Listeners As New List(Of HrtfListener)

        <JsonIgnore>
        Public ReadOnly Property Current As HrtfListener
            Get
                Return Listeners.Single(Function(item) item.Id = SelectedId)
            End Get
        End Property
    End Class

    Public Sub New(Optional filePath As String = Nothing)
        If filePath Is Nothing Then
            Dim root = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData)
            If String.IsNullOrEmpty(root) Then Throw New IOException("无法定位本地应用数据目录。")
            filePath = Path.Combine(root, "3FP", "HrtfLibrary.json")
        End If
        _filePath = JsonPath(filePath)
        Try
            _snapshot = File.ReadAllBytes(_filePath)
            Validate(ReadSnapshot())
        Catch ex As IOException When TypeOf ex Is FileNotFoundException OrElse TypeOf ex Is DirectoryNotFoundException
            Dim first As New HrtfListener()
            Dim data As New LibraryData With {.Version = 1, .SelectedId = first.Id}
            data.Listeners.Add(first)
            _snapshot = JsonSerializer.SerializeToUtf8Bytes(data, Options)
        End Try
    End Sub

    Private Function ReadSnapshot() As LibraryData
        Using stream As New MemoryStream(_snapshot, writable:=False)
            Return JsonSerializer.Deserialize(Of LibraryData)(stream)
        End Using
    End Function

    Public ReadOnly Property Listeners As IReadOnlyList(Of HrtfListener)
        Get
            Return ReadSnapshot().Listeners
        End Get
    End Property

    Public ReadOnly Property Current As HrtfListener
        Get
            Return ReadSnapshot().Current
        End Get
    End Property

    Public ReadOnly Property Models As IReadOnlyList(Of HrtfModel)
        Get
            Return Current.Models
        End Get
    End Property

    Public Function AddListener(name As String) As HrtfListener
        Dim data = ReadSnapshot()
        Dim listener As New HrtfListener With {.Name = ListenerName(name)}
        data.Listeners.Add(listener)
        data.SelectedId = listener.Id
        Commit(data)
        Return listener
    End Function

    Private Shared Function ListenerName(name As String) As String
        If String.IsNullOrWhiteSpace(name) Then Throw New ArgumentException("听者名称不能为空。")
        Return name.Trim()
    End Function

    Public Sub RenameListener(id As String, name As String)
        Dim data = ReadSnapshot()
        data.Listeners.Single(Function(item) item.Id = id).Name = ListenerName(name)
        Commit(data)
    End Sub

    Public Sub SelectListener(id As String)
        Dim data = ReadSnapshot()
        data.SelectedId = data.Listeners.Single(Function(item) item.Id = id).Id
        Commit(data)
    End Sub

    Public Sub RemoveListener(id As String)
        Dim data = ReadSnapshot()
        data.Listeners.Remove(data.Listeners.Single(Function(item) item.Id = id))
        If data.Listeners.Count = 0 Then data.Listeners.Add(New HrtfListener())
        If data.SelectedId = id Then data.SelectedId = data.Listeners(0).Id
        Commit(data)
    End Sub

    ' 与原生 SofaRenderer 的路径、大小限制对齐。实际 SOFA 解析由渲染器负责。
    Private Shared Function IsLocalSofa(filePath As String) As Boolean
        Return Not String.IsNullOrEmpty(filePath) AndAlso filePath.Length > 3 AndAlso
            Char.IsAsciiLetter(filePath(0)) AndAlso filePath(1) = ":"c AndAlso Path.IsPathFullyQualified(filePath) AndAlso
            Path.GetExtension(filePath).Equals(".sofa", StringComparison.OrdinalIgnoreCase) AndAlso
            filePath.IndexOf(":"c, 2) < 0
    End Function

    Private Shared Function Fingerprint(filePath As String) As String
        If Not IsLocalSofa(filePath) OrElse New DriveInfo(filePath).DriveType = DriveType.Network Then
            Throw New ArgumentException("请选择本地磁盘上的 .sofa 文件。")
        End If
        Using stream As New FileStream(filePath, FileMode.Open, FileAccess.Read, FileShare.Read)
            If stream.Length = 0 OrElse stream.Length > 128L * 1024 * 1024 Then
                Throw New InvalidDataException("SOFA 文件不能为空或超过 128 MiB。")
            End If
            Return Convert.ToHexString(SHA256.HashData(stream))
        End Using
    End Function

    Public Function ImportSofa(filePath As String, Optional source As String = "") As HrtfModel
        If Not IsLocalSofa(filePath) Then Throw New ArgumentException("请选择本地 .sofa 文件的绝对路径。")
        Dim fullPath = Path.GetFullPath(filePath)
        Dim hash = Fingerprint(fullPath)
        Dim data = ReadSnapshot()
        Dim model = data.Current.Models.SingleOrDefault(Function(item) item.Id = hash)
        If model Is Nothing Then
            model = New HrtfModel With {.Sha256 = hash}
            data.Current.Models.Add(model)
        End If
        ' 同内容迁移后重新绑定；同路径换内容时保留原指纹，旧推荐不会指向新内容。
        model.FilePath = fullPath
        If Not String.IsNullOrWhiteSpace(source) Then model.Source = source.Trim()
        Commit(data)
        Return model
    End Function

    Public Function VerifyModel(id As String) As Boolean
        Dim model = Models.SingleOrDefault(Function(item) item.Id = id)
        If model Is Nothing Then Return False
        Return VerifyContent(model)
    End Function

    ' 试听和写入草稿前按内容指纹复核。同路径换内容后，旧记录不得继续当作已测试模型。
    Friend Shared Function VerifyContent(model As HrtfModel) As Boolean
        If model Is Nothing Then Return False
        If model.Id = BasicId Then Return True
        Try
            Return Fingerprint(model.FilePath) = model.Sha256
        Catch ex As Exception When TypeOf ex Is IOException OrElse TypeOf ex Is UnauthorizedAccessException OrElse
            TypeOf ex Is ArgumentException OrElse TypeOf ex Is InvalidDataException OrElse TypeOf ex Is NotSupportedException
            Return False
        End Try
    End Function

    Public Sub UpdateSource(id As String, source As String)
        If id = BasicId Then Throw New InvalidOperationException("内置模型不可修改。")
        Dim data = ReadSnapshot()
        data.Current.Models.Single(Function(item) item.Id = id).Source = If(source, "").Trim()
        Commit(data)
    End Sub

    Public Sub RemoveModel(id As String)
        If id = BasicId Then Throw New InvalidOperationException("内置模型不可移除。")
        Dim data = ReadSnapshot()
        Dim listener = data.Current
        listener.Models.Remove(listener.Models.Single(Function(item) item.Id = id))
        If listener.RecommendedModelId = id Then listener.RecommendedModelId = BasicId
        Commit(data)
    End Sub

    ' ABX 仅检验可辨性：单独保存复测报告，不覆盖定位报告，不改变推荐，
    ' 也不要求未参加本轮的推荐文件在线。
    Public Sub SaveReport(report As String)
        Dim data = ReadSnapshot()
        data.Current.AbxReport = If(report, "")
        Commit(data)
    End Sub

    Public Sub SaveResult(modelId As String, report As String)
        If Not VerifyModel(modelId) Then Throw New InvalidOperationException("推荐模型不存在或文件已改变，请重新导入。")
        Dim data = ReadSnapshot()
        data.Current.RecommendedModelId = modelId
        data.Current.Report = If(report, "")
        Commit(data)
    End Sub

    ''' <summary>仅导出当前听者。包含本地路径和来源，未嵌入原始文件。</summary>
    Public Sub Export(filePath As String)
        Dim target = JsonPath(filePath)
        If target.Equals(_filePath, StringComparison.OrdinalIgnoreCase) Then Throw New ArgumentException("不能覆盖听者库。")
        WriteAtomic(target, JsonSerializer.SerializeToUtf8Bytes(Current, Options))
    End Sub

    Private Shared Function JsonPath(filePath As String) As String
        Dim fullPath = Path.GetFullPath(filePath)
        If Not Path.GetExtension(fullPath).Equals(".json", StringComparison.OrdinalIgnoreCase) Then
            Throw New ArgumentException("请选择 .json 文件。")
        End If
        Return fullPath
    End Function

    Private Shared Sub Validate(data As LibraryData)
        If data Is Nothing OrElse data.Version <> 1 OrElse data.Listeners Is Nothing Then
            Throw New InvalidDataException("听者库格式或版本不受支持。")
        End If
        Dim ids As New HashSet(Of String)(StringComparer.Ordinal)
        For Each listener In data.Listeners
            If listener Is Nothing OrElse String.IsNullOrWhiteSpace(listener.Id) OrElse Not ids.Add(listener.Id) OrElse
                String.IsNullOrWhiteSpace(listener.Name) OrElse listener.Models Is Nothing Then
                Throw New InvalidDataException("听者档案损坏。")
            End If
            Dim modelIds As New HashSet(Of String)(StringComparer.Ordinal)
            For Each model In listener.Models
                If model Is Nothing OrElse model.Sha256 Is Nothing OrElse model.FilePath Is Nothing OrElse
                    Not modelIds.Add(model.Id) OrElse
                    If(model.Id = BasicId, model.FilePath.Length <> 0,
                       Not IsLocalSofa(model.FilePath) OrElse model.Sha256.Length <> 64 OrElse
                       Not model.Sha256.All(Function(c) Char.IsAsciiHexDigitUpper(c))) Then
                    Throw New InvalidDataException("听者模型记录损坏。")
                End If
            Next
            If Not modelIds.Contains(BasicId) OrElse Not modelIds.Contains(listener.RecommendedModelId) Then
                Throw New InvalidDataException("缺少内置模型或推荐模型。")
            End If
        Next
        If Not ids.Contains(data.SelectedId) Then Throw New InvalidDataException("找不到选中的听者。")
    End Sub

    Private Sub Commit(data As LibraryData)
        Validate(data)
        Dim bytes = JsonSerializer.SerializeToUtf8Bytes(data, Options)
        WriteAtomic(_filePath, bytes)
        _snapshot = bytes
    End Sub

    Private Shared Sub WriteAtomic(target As String, bytes As Byte())
        Dim folder = Path.GetDirectoryName(target)
        Directory.CreateDirectory(folder)
        Dim temp = Path.Combine(folder, Path.GetRandomFileName())
        Dim created = False
        Try
            Using stream As New FileStream(temp, FileMode.CreateNew, FileAccess.Write, FileShare.None)
                created = True
                stream.Write(bytes, 0, bytes.Length)
                stream.Flush(True)
            End Using
            File.Move(temp, target, overwrite:=True)
            created = False
        Finally
            If created Then File.Delete(temp)
        End Try
    End Sub
End Class
