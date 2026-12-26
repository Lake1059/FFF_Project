Imports System.IO
Imports System.Reflection
Imports System.Security.Cryptography

''' <summary>
''' 单文件发布的原生运行库自解包：构建时 PlayerBundledNative / DiscRuntime 以嵌入资源
''' （LogicalName = NativeRuntime.文件名）编进托管程序集，启动时写回 exe 同目录，
''' 由现有 FFF.Native 搜索序直接加载，不写 %TEMP%\.net 或任何用户目录。
''' 散装发布没有这些资源，本方法为空操作。
''' </summary>
Friend Module 原生运行库自解包
    Private Const 资源前缀 As String = "NativeRuntime."
    Private 已完成 As Boolean

    Friend Sub 确保原生运行库已就绪()
        If 已完成 Then Return
        已完成 = True
        Dim 程序集 = GetType(原生运行库自解包).Assembly
        Dim 资源名集合 = 程序集.GetManifestResourceNames()
        Array.Sort(资源名集合, StringComparer.Ordinal)
        Dim 目标目录 = AppContext.BaseDirectory
        For Each 资源名 In 资源名集合
            If Not 资源名.StartsWith(资源前缀, StringComparison.Ordinal) Then Continue For
            Dim 文件名 = 资源名.Substring(资源前缀.Length)
            If Not 是安全文件名(文件名) Then
                Throw New InvalidOperationException("单文件内嵌原生运行库名称非法：" & 资源名)
            End If
            Dim 目标路径 = Path.Combine(目标目录, 文件名)
            Using 资源 = 程序集.GetManifestResourceStream(资源名)
                If 资源 Is Nothing Then
                    Throw New InvalidOperationException("无法打开内嵌原生运行库资源：" & 资源名)
                End If
                If 与已有文件一致(目标路径, 资源) Then Continue For
                写入目标(目标目录, 文件名, 目标路径, 资源)
            End Using
        Next
    End Sub

    Private Function 是安全文件名(文件名 As String) As Boolean
        If String.IsNullOrWhiteSpace(文件名) Then Return False
        If 文件名 = "." OrElse 文件名 = ".." Then Return False
        If Path.GetFileName(文件名) <> 文件名 Then Return False
        Return 文件名.IndexOfAny(Path.GetInvalidFileNameChars()) < 0
    End Function

    Private Function 与已有文件一致(目标路径 As String, 资源 As Stream) As Boolean
        Dim 信息 As New FileInfo(目标路径)
        If Not 信息.Exists OrElse 信息.Length <> 资源.Length Then Return False
        Try
            Dim 资源哈希 = SHA256.HashData(资源)
            资源.Position = 0
            Using 文件流 = File.OpenRead(目标路径)
                Dim 文件哈希 = SHA256.HashData(文件流)
                Return CryptographicOperations.FixedTimeEquals(资源哈希, 文件哈希)
            End Using
        Catch ex As IOException
            Return False
        End Try
    End Function

    Private Sub 写入目标(目标目录 As String, 文件名 As String, 目标路径 As String, 资源 As Stream)
        Dim 临时路径 = Path.Combine(目标目录, "." & 文件名 & ".new-" & Guid.NewGuid().ToString("N"))
        Try
            Using 输出 = New FileStream(临时路径, FileMode.CreateNew, FileAccess.Write, FileShare.None, 65536, FileOptions.SequentialScan)
                资源.CopyTo(输出)
            End Using
            Try
                File.Move(临时路径, 目标路径, True)
            Catch ex As Exception When TypeOf ex Is IOException OrElse TypeOf ex Is UnauthorizedAccessException
                Throw New InvalidOperationException(
                    "无法把内嵌原生运行库写入程序目录：" & 目标路径 &
                    "。请确认程序目录可写，且没有旧版本 FFF.Player 正在运行。", ex)
            End Try
        Finally
            Try
                If File.Exists(临时路径) Then File.Delete(临时路径)
            Catch ex As Exception
            End Try
        End Try
    End Sub
End Module
