Imports System.IO
Imports System.IO.Compression
Imports System.Reflection
Imports System.Security.Cryptography

''' <summary>
''' 单文件发布的原生运行库自解包：构建时 PlayerBundledNative / DiscRuntime 经 Brotli 压缩后
''' 以嵌入资源（NativeRuntime.<文件名>.br）编进托管程序集，另有 NativeRuntime.manifest
''' 记录每个文件的原始长度与 SHA-256。启动时按需解压写回 exe 同目录，由现有 FFF.Native
''' 搜索序直接加载，不写 %TEMP%\.net 或任何用户目录。非单文件构建没有这些资源，本方法为空操作。
''' </summary>
Friend Module 原生运行库自解包
    Private Const 资源前缀 As String = "NativeRuntime."
    Private Const 清单资源名 As String = "NativeRuntime.manifest"
    Private 已完成 As Boolean

    Friend Sub 确保原生运行库已就绪()
        If 已完成 Then Return
        已完成 = True
        Dim 程序集 = GetType(原生运行库自解包).Assembly
        Using 清单流 = 程序集.GetManifestResourceStream(清单资源名)
            If 清单流 Is Nothing Then Return ' 非单文件构建：无内嵌原生运行库
            Dim 目标目录 = AppContext.BaseDirectory
            Using 读取器 = New StreamReader(清单流, Text.Encoding.UTF8)
                Dim 行 = 读取器.ReadLine()
                While 行 IsNot Nothing
                    If 行.Length > 0 Then 解包一项(程序集, 目标目录, 行)
                    行 = 读取器.ReadLine()
                End While
            End Using
        End Using
    End Sub

    Private Sub 解包一项(程序集 As Assembly, 目标目录 As String, 清单行 As String)
        Dim 字段 = 清单行.Split("|"c)
        If 字段.Length <> 3 Then
            Throw New InvalidOperationException("单文件原生运行库清单格式非法：" & 清单行)
        End If
        Dim 文件名 = 字段(0)
        Dim 长度 As Long
        If Not 是安全文件名(文件名) OrElse Not Long.TryParse(字段(1), 长度) OrElse 长度 < 1 Then
            Throw New InvalidOperationException("单文件原生运行库清单条目非法：" & 清单行)
        End If
        Dim 期望哈希 = 字段(2)
        Dim 目标路径 = Path.Combine(目标目录, 文件名)
        If 与已有文件一致(目标路径, 长度, 期望哈希) Then Return

        Dim 资源名 = 资源前缀 & 文件名 & ".br"
        Using 压缩流 = 程序集.GetManifestResourceStream(资源名)
            If 压缩流 Is Nothing Then
                Throw New InvalidOperationException("无法打开内嵌原生运行库资源：" & 资源名)
            End If
            Dim 临时路径 = Path.Combine(目标目录, "." & 文件名 & ".new-" & Guid.NewGuid().ToString("N"))
            Try
                Try
                    Using 输出 = New FileStream(临时路径, FileMode.CreateNew, FileAccess.Write, FileShare.None, 65536, FileOptions.SequentialScan)
                        Using 解压 = New BrotliStream(压缩流, CompressionMode.Decompress)
                            解压.CopyTo(输出)
                        End Using
                    End Using
                    If New FileInfo(临时路径).Length <> 长度 OrElse Not 文件哈希一致(临时路径, 期望哈希) Then
                        Throw New InvalidOperationException("解压后的原生运行库校验不符：" & 文件名)
                    End If
                    ' 首次启动时多个实例可能同时解包：目标已存在时优先原子替换；
                    ' 若目标正被另一实例加载/写入，只要它最终已与本包一致就接受。
                    If File.Exists(目标路径) Then
                        Try
                            File.Replace(临时路径, 目标路径, Nothing)
                        Catch ex As IOException When 与已有文件一致(目标路径, 长度, 期望哈希)
                            ' 另一个实例已经完成同一份文件的解包。
                        End Try
                    Else
                        Try
                            File.Move(临时路径, 目标路径)
                        Catch ex As IOException When File.Exists(目标路径) AndAlso
                               与已有文件一致(目标路径, 长度, 期望哈希)
                            ' 另一个实例抢先写入了同一份文件。
                        End Try
                    End If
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
        End Using
    End Sub

    Private Function 是安全文件名(文件名 As String) As Boolean
        If String.IsNullOrWhiteSpace(文件名) Then Return False
        If 文件名 = "." OrElse 文件名 = ".." Then Return False
        If 文件名.EndsWith("."c) OrElse 文件名.EndsWith(" "c) Then Return False
        If Path.GetFileName(文件名) <> 文件名 Then Return False
        If 文件名.IndexOfAny(Path.GetInvalidFileNameChars()) >= 0 Then Return False
        Dim 主名 = 文件名.Split("."c)(0).TrimEnd(" "c).ToUpperInvariant()
        If 主名 = "CON" OrElse 主名 = "PRN" OrElse 主名 = "AUX" OrElse 主名 = "NUL" Then Return False
        If 主名.Length = 4 AndAlso
            (主名.StartsWith("COM", StringComparison.Ordinal) OrElse
             主名.StartsWith("LPT", StringComparison.Ordinal)) AndAlso
            主名(3) >= "1"c AndAlso 主名(3) <= "9"c Then Return False
        Return True
    End Function

    Private Function 文件哈希一致(路径 As String, 期望哈希 As String) As Boolean
        Using 文件流 = File.OpenRead(路径)
            Dim 哈希 = Convert.ToHexString(SHA256.HashData(文件流))
            Return String.Equals(哈希, 期望哈希, StringComparison.OrdinalIgnoreCase)
        End Using
    End Function

    Private Function 与已有文件一致(目标路径 As String, 期望长度 As Long, 期望哈希 As String) As Boolean
        Dim 信息 As New FileInfo(目标路径)
        If Not 信息.Exists OrElse 信息.Length <> 期望长度 Then Return False
        Try
            Return 文件哈希一致(目标路径, 期望哈希)
        Catch ex As IOException
            Return False
        End Try
    End Function
End Module
