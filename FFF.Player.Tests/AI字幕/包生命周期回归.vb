Imports System
Imports System.Collections.Generic
Imports System.IO
Imports System.IO.Compression
Imports System.Net
Imports System.Net.Http
Imports System.Linq
Imports System.Security.Cryptography
Imports System.Threading
Imports System.Threading.Tasks
Imports FFF.Player

''' <summary>
''' AI 字幕包完整生命周期的有限内存 HTTP 回归：自定义 HttpMessageHandler 返回小文件和 ZIP，
''' 产品下载器仍经真实 HttpClient 下载、校验、解压、组包，然后调用产品删除器；不启动监听端口。
''' 没有上游请求，也不触碰测试临时目录以外的数据。
''' 集成入口：FFF.Player.Tests.exe --ai-pack-lifecycle-regression
''' </summary>
Friend Module 包生命周期回归
    Private 检查数 As Integer

    Friend Function 运行() As Integer
        检查数 = 0
        Dim 临时根 = Directory.CreateTempSubdirectory("3FP-AiPackLifecycle-")
        Try
            Using 夹具 As New 本地夹具客户端()
                成功下载解压载入删除Async(临时根.FullName, 夹具).GetAwaiter().GetResult()
                Zip路径穿越防护Async(临时根.FullName, 夹具).GetAwaiter().GetResult()
                拒绝混合目录和错误包型Async(临时根.FullName, 夹具).GetAwaiter().GetResult()
            End Using
            Console.WriteLine($"AI 字幕包生命周期回归：{检查数} 项通过")
            Return 0
        Catch ex As Exception
            Console.Error.WriteLine(ex.ToString())
            Return 1
        Finally
            临时根.Delete(recursive:=True)
        End Try
    End Function

    Private Sub 检查(条件 As Boolean, 名称 As String)
        If Not 条件 Then Throw New InvalidOperationException("FAIL " & 名称)
        检查数 += 1
        Console.WriteLine("PASS " & 名称)
    End Sub

    Private Async Function 成功下载解压载入删除Async(临时根 As String,
                                                   夹具 As 本地夹具客户端) As Task
        Dim 根 = Path.Combine(临时根, "owned-onnx-runtime")
        Dim 清单 = 建立小包清单(夹具, zip路径穿越:=False)
        Dim 错误 = Await Ai字幕包下载器.下载包Async(
            根, Ai字幕包下载器.包类型.GpuCpu, Nothing, CancellationToken.None, 清单, 夹具.Client)

        检查(错误 = String.Empty, "finite in-memory HTTP payloads download and package successfully")
        检查(夹具.请求数 = 清单.Count, "only custom-handler fixture endpoints were requested")
        检查(Ai字幕包.有指定类型归属哨兵(根, "GpuCpu"), "download writes typed ownership marker")
        检查(File.Exists(Path.Combine(根, "runtime", "vulkan", "llama-server.exe")),
              "runtime ZIP extracts at its declared destination")
        检查(File.Exists(Path.Combine(根, "runtime", "python", "python.exe")),
              "embedded Python ZIP extracts at its declared destination")
        检查(File.Exists(Path.Combine(根, "runtime", "python", "Lib", "site-packages", "numpy", "__init__.py")),
              "wheel ZIP extracts into site-packages")
        检查(File.Exists(Path.Combine(根, "model", "Qwen3-ASR-0.6B-Q8_0.gguf")) AndAlso
              File.Exists(Path.Combine(根, "model", "mmproj-Qwen3-ASR-0.6B-Q8_0.gguf")),
              "small fixture model files are published")
        检查(File.Exists(Path.Combine(根, Ai字幕包.清单文件名)) AndAlso
              File.Exists(Path.Combine(根, "asr_worker.py")), "package manifest and embedded worker are assembled")

        Dim 载入错误 As String = Nothing
        Dim 包 = Ai字幕包.载入(根, 载入错误)
        检查(包 IsNot Nothing AndAlso 载入错误 = String.Empty AndAlso 包.引擎 = Ai字幕包.引擎Llama,
              "assembled package passes the real package loader")

        Dim 错误包型 = False
        Try
            Ai字幕包.删除指定下载包(根, "Npu")
        Catch ex As IOException
            错误包型 = True
        End Try
        检查(错误包型 AndAlso Directory.Exists(根), "wrong package type cannot delete the fixture package")

        Dim 外部资料 = Path.Combine(临时根, "unrelated-note.txt")
        File.WriteAllText(外部资料, "leave outside package untouched")
        Ai字幕包.删除指定下载包(根, "GpuCpu")
        检查(Not Directory.Exists(根), "real package deletion removes the selected owned package")
        检查(File.ReadAllText(外部资料) = "leave outside package untouched",
              "package deletion leaves neighboring user data untouched")
    End Function

    Private Async Function Zip路径穿越防护Async(临时根 As String,
                                             夹具 As 本地夹具客户端) As Task
        Dim 根 = Path.Combine(临时根, "zip-traversal-package")
        Dim 清单 = 建立小包清单(夹具, zip路径穿越:=True)
        Dim 拒绝 As Boolean
        Try
            Await Ai字幕包下载器.下载包Async(
                根, Ai字幕包下载器.包类型.GpuCpu, Nothing, CancellationToken.None, 清单, 夹具.Client)
        Catch ex As InvalidDataException
            拒绝 = True
        Catch ex As IOException
            拒绝 = True
        End Try
        检查(拒绝, "ZIP entry escaping extraction root is rejected by real extractor")
        检查(Not File.Exists(Path.Combine(根, "runtime", "escape-marker.txt")),
              "traversal entry writes no file outside extraction destination")
        检查(Ai字幕包.有指定类型归属哨兵(根, "GpuCpu"), "failed extraction remains a marked resumable package")

        Ai字幕包.删除指定下载包(根, "GpuCpu")
        检查(Not Directory.Exists(根), "marked partial package can be removed with the real deleter")
    End Function

    Private Async Function 拒绝混合目录和错误包型Async(临时根 As String,
                                                  夹具 As 本地夹具客户端) As Task
        Dim 混合目录 = Path.Combine(临时根, "unowned-with-user-data")
        Directory.CreateDirectory(混合目录)
        Dim 用户文件 = Path.Combine(混合目录, "keep.txt")
        File.WriteAllText(用户文件, "user-owned")
        Dim 请求前 = 夹具.请求数
        Dim 错误 = Await Ai字幕包下载器.下载包Async(
            混合目录, Ai字幕包下载器.包类型.GpuCpu, Nothing, CancellationToken.None,
            建立小包清单(夹具, zip路径穿越:=False), 夹具.Client)
        检查(错误.Contains("其它文件", StringComparison.Ordinal) AndAlso
              File.ReadAllText(用户文件) = "user-owned" AndAlso
              Not File.Exists(Path.Combine(混合目录, Ai字幕包.哨兵文件名)),
              "nonempty unowned directory is rejected without writing or deleting user data")
        检查(夹具.请求数 = 请求前, "rejected user directory triggers no HTTP request")

        Dim 归属目录 = Path.Combine(临时根, "owned-other-type")
        Directory.CreateDirectory(归属目录)
        检查(Ai字幕包.写归属哨兵(归属目录, "Npu"), "different-type fixture marker created")
        请求前 = 夹具.请求数
        错误 = Await Ai字幕包下载器.下载包Async(
            归属目录, Ai字幕包下载器.包类型.GpuCpu, Nothing, CancellationToken.None,
            建立小包清单(夹具, zip路径穿越:=False), 夹具.Client)
        检查(错误.Contains("另一种推理包", StringComparison.Ordinal) AndAlso
              Ai字幕包.有指定类型归属哨兵(归属目录, "Npu") AndAlso 夹具.请求数 = 请求前,
              "owned package of another type is rejected before download")
    End Function

    Private Function 建立小包清单(夹具 As 本地夹具客户端,
                                   zip路径穿越 As Boolean) As List(Of Ai字幕包下载器.包文件项)
        Dim 清单 As New List(Of Ai字幕包下载器.包文件项)
        添加下载项(清单, 夹具, "model/Qwen3-ASR-0.6B-Q8_0.gguf", Text.Encoding.UTF8.GetBytes("tiny-main-gguf-fixture"))
        添加下载项(清单, 夹具, "model/mmproj-Qwen3-ASR-0.6B-Q8_0.gguf", Text.Encoding.UTF8.GetBytes("tiny-mmproj-fixture"))

        Dim 运行时项 As New Ai字幕包下载器.包文件项 With {
            .相对路径 = "runtime.zip", .解压到 = "runtime/vulkan"}
        Dim 运行时文件 As New List(Of ZipFixture) From {
            New ZipFixture("llama-server.exe", Text.Encoding.UTF8.GetBytes("fixture-runtime"))}
        If zip路径穿越 Then
            运行时文件.Add(New ZipFixture("../escape-marker.txt", Text.Encoding.UTF8.GetBytes("must-not-escape")))
        End If
        夹具.添加("runtime.zip", 建立Zip(运行时文件.ToArray()))
        添加已有源(运行时项, 夹具, "runtime.zip")
        清单.Add(运行时项)

        Dim Python项 As New Ai字幕包下载器.包文件项 With {
            .相对路径 = "python-embed.zip", .解压到 = "runtime/python"}
        夹具.添加("python-embed.zip", 建立Zip({
            New ZipFixture("python.exe", Text.Encoding.UTF8.GetBytes("fixture-python")),
            New ZipFixture("python312.zip", Text.Encoding.UTF8.GetBytes("fixture-stdlib"))}))
        添加已有源(Python项, 夹具, "python-embed.zip")
        清单.Add(Python项)

        Dim Numpy项 As New Ai字幕包下载器.包文件项 With {
            .相对路径 = "numpy.whl", .解压到 = "runtime/python/Lib/site-packages"}
        夹具.添加("numpy.whl", 建立Zip({
            New ZipFixture("numpy/__init__.py", Text.Encoding.UTF8.GetBytes("# fixture numpy"))}))
        添加已有源(Numpy项, 夹具, "numpy.whl")
        清单.Add(Numpy项)
        Return 清单
    End Function

    Private Sub 添加下载项(清单 As List(Of Ai字幕包下载器.包文件项),
                             夹具 As 本地夹具客户端, 路径 As String, 数据 As Byte())
        夹具.添加(路径, 数据)
        Dim 项 As New Ai字幕包下载器.包文件项 With {.相对路径 = 路径}
        添加已有源(项, 夹具, 路径)
        清单.Add(项)
    End Sub

    Private Sub 添加已有源(项 As Ai字幕包下载器.包文件项,
                           夹具 As 本地夹具客户端, 路径 As String)
        Dim 数据 = 夹具.读取夹具(路径)
        项.源列表.Add(New Ai字幕包下载器.包源(
            夹具.地址 & "files/" & Uri.EscapeDataString(路径),
            数据.LongLength, Convert.ToHexString(SHA256.HashData(数据))))
    End Sub

    Private NotInheritable Class ZipFixture
        Friend Sub New(名称 As String, 内容 As Byte())
            Me.名称 = 名称
            Me.内容 = 内容
        End Sub
        Friend ReadOnly 名称 As String
        Friend ReadOnly 内容 As Byte()
    End Class

    Private Function 建立Zip(ParamArray 条目 As ZipFixture()) As Byte()
        Using 输出 As New MemoryStream()
            Using 压缩 As New ZipArchive(输出, ZipArchiveMode.Create, leaveOpen:=True)
                For Each 条目项 In 条目
                    Dim 项 = 压缩.CreateEntry(条目项.名称, CompressionLevel.NoCompression)
                    Using 流 = 项.Open()
                        流.Write(条目项.内容, 0, 条目项.内容.Length)
                    End Using
                Next
            End Using
            Return 输出.ToArray()
        End Using
    End Function

    ''' <summary>只返回测试显式注册的字节；自定义 handler 不创建 socket 或外连。</summary>
    Private NotInheritable Class 本地夹具客户端
        Implements IDisposable

        Private ReadOnly 文件 As New Dictionary(Of String, Byte())(StringComparer.Ordinal)
        Private ReadOnly 处理器 As 有限字节处理器
        Private _地址 As String = "http://fixture.invalid/"
        Private _客户端 As HttpClient
        Private 请求总数 As Integer

        Friend Sub New()
            处理器 = New 有限字节处理器(文件, AddressOf 增加请求数)
            _客户端 = New HttpClient(处理器)
        End Sub

        Friend ReadOnly Property 地址 As String
            Get
                Return _地址
            End Get
        End Property

        Friend ReadOnly Property Client As HttpClient
            Get
                Return _客户端
            End Get
        End Property

        Friend ReadOnly Property 请求数 As Integer
            Get
                Return Volatile.Read(请求总数)
            End Get
        End Property

        Friend Sub 添加(路径 As String, 内容 As Byte())
            文件(路径) = DirectCast(内容.Clone(), Byte())
        End Sub

        Friend Function 读取夹具(路径 As String) As Byte()
            Return DirectCast(文件(路径).Clone(), Byte())
        End Function

        Private Sub 增加请求数()
            Interlocked.Increment(请求总数)
        End Sub

        Public Sub Dispose() Implements IDisposable.Dispose
            If _客户端 IsNot Nothing Then _客户端.Dispose()
        End Sub
    End Class

    Private NotInheritable Class 有限字节处理器
        Inherits HttpMessageHandler

        Private ReadOnly 文件 As Dictionary(Of String, Byte())
        Private ReadOnly 请求计数器 As Action

        Friend Sub New(文件 As Dictionary(Of String, Byte()), 请求计数器 As Action)
            Me.文件 = 文件
            Me.请求计数器 = 请求计数器
        End Sub

        Protected Overrides Function SendAsync(请求 As HttpRequestMessage,
                                                取消 As CancellationToken) As Task(Of HttpResponseMessage)
            取消.ThrowIfCancellationRequested()
            请求计数器()
            If 请求.Method <> HttpMethod.Get OrElse 请求.RequestUri Is Nothing OrElse
                Not String.Equals(请求.RequestUri.Host, "fixture.invalid", StringComparison.OrdinalIgnoreCase) Then
                Return Task.FromResult(New HttpResponseMessage(HttpStatusCode.BadRequest))
            End If

            Dim 相对路径 = Uri.UnescapeDataString(请求.RequestUri.AbsolutePath.TrimStart("/"c))
            Dim 数据 As Byte() = Nothing
            If Not 相对路径.StartsWith("files/", StringComparison.Ordinal) OrElse
                Not 文件.TryGetValue(相对路径.Substring("files/".Length), 数据) Then
                Return Task.FromResult(New HttpResponseMessage(HttpStatusCode.NotFound))
            End If

            Return Task.FromResult(New HttpResponseMessage(HttpStatusCode.OK) With {
                .Content = New ByteArrayContent(DirectCast(数据.Clone(), Byte()))})
        End Function
    End Class
End Module
