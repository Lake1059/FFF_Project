Option Strict On
Option Infer On

Imports System.IO
Imports System.Text.Json
Imports FFF.Player

Friend Module HrtfLibraryTests
    Friend Function 运行() As Integer
        Dim root = Path.Combine(Path.GetTempPath(), "3FP-HrtfLibrary-" & Guid.NewGuid().ToString("N"))
        Directory.CreateDirectory(root)
        Try
            TestProfiles(root)
            TestLegacyReport(root)
            TestFailedWrite(root)
            Console.WriteLine("HRTF 听者库回归通过")
            Return 0
        Catch ex As Exception
            Console.Error.WriteLine(ex.ToString())
            Return 1
        Finally
            Directory.Delete(root, recursive:=True)
        End Try
    End Function

    Private Sub TestProfiles(root As String)
        Dim store = Path.Combine(root, "library.json")
        Dim library As New HrtfLibrary(store)
        Dim first = library.Current.Id
        Check(library.Models.Count = 1 AndAlso library.VerifyModel("basic"), "默认模型")
        Reject(Of InvalidOperationException)(Sub() library.RemoveModel("basic"))
        Reject(Of ArgumentException)(Sub() library.AddListener("  "))
        Dim second = library.AddListener("听者乙")
        library.RenameListener(second.Id, " 乙 ")
        Check(library.Current.Name = "乙", "新增自动选中、重命名")

        ' 文件内容仅用于身份校验，实际 SOFA 解码由原生测试覆盖。
        Dim original = Path.Combine(root, "声音.sofa")
        Dim moved = Path.Combine(root, "copy.SOFA")
        File.WriteAllBytes(original, New Byte() {97, 98, 99})
        File.Copy(original, moved)
        Reject(Of ArgumentException)(Sub() library.ImportSofa(store))
        Reject(Of ArgumentException)(Sub() library.ImportSofa("\\server\share\a.sofa"))
        Dim model = library.ImportSofa(original, "公开数据")
        Check(model.Sha256 = "BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD", "SHA256")
        Dim rebound = library.ImportSofa(moved)
        Check(rebound.Id = model.Id AndAlso library.Models.Count = 2 AndAlso rebound.FilePath = moved AndAlso
              rebound.Source = "公开数据", "内容去重、重新绑定、保留来源")
        library.UpdateSource(model.Id, "示例来源")
        library.SaveResult(model.Id, "方向结果")
        library.SaveReport("ABX 结果")
        library = New HrtfLibrary(store)
        Check(library.Current.Id = second.Id AndAlso library.Current.RecommendedModelId = model.Id AndAlso
              library.Models(1).Source = "示例来源" AndAlso library.VerifyModel(model.Id) AndAlso
              library.Current.Report = "方向结果" AndAlso library.Current.AbxReport = "ABX 结果",
              "选中状态、推荐、定位与 ABX 报告重载")
        Dim output = Path.Combine(root, "export.json")
        library.Export(output)
        Using doc = JsonDocument.Parse(File.ReadAllText(output))
            Check(doc.RootElement.GetProperty("Id").GetString() = second.Id AndAlso
                  doc.RootElement.GetProperty("Report").GetString() = "方向结果" AndAlso
                  doc.RootElement.GetProperty("AbxReport").GetString() = "ABX 结果", "导出当前听者两类报告")
        End Using
        Reject(Of ArgumentException)(Sub() library.Export(store))
        Reject(Of ArgumentException)(Sub() library.Export(moved))
        library.SelectListener(first)
        Check(library.Models.Count = 1 AndAlso library.Current.Report = "" AndAlso library.Current.AbxReport = "", "听者隔离")
        library.SelectListener(second.Id)
        File.WriteAllBytes(moved, New Byte() {97, 98, 100})
        Check(Not library.VerifyModel(model.Id), "同长文件替换后失效")
        Check(Not HrtfLibrary.VerifyContent(library.Models.Single(Function(item) item.Id = model.Id)), "播放前内容复核")
        Check(HrtfLibrary.VerifyContent(library.Models(0)), "内置模型内容复核")
        Reject(Of InvalidOperationException)(Sub() library.SaveResult(model.Id, "失效模型"))
        File.Delete(moved)
        Check(Not library.VerifyModel(model.Id), "文件缺失")
        library.ImportSofa(original)
        library.RemoveModel(model.Id)
        Check(library.Current.RecommendedModelId = "basic" AndAlso File.Exists(original), "移除推荐仅解除绑定")
        library.ImportSofa(original)
        library.RemoveListener(second.Id)
        Check(library.Current.Id = first AndAlso File.Exists(original), "删除听者保留原文件")
        library.RemoveListener(first)
        Check(library.Listeners.Count = 1 AndAlso library.Current.Id <> first, "末位删除后重建默认听者")
    End Sub

    ' 旧档案没有 AbxReport 字段：按空报告迁移，后续 ABX 复测不得清空定位报告。
    Private Sub TestLegacyReport(root As String)
        Dim store = Path.Combine(root, "legacy.json")
        Dim legacy = "{""Version"":1,""SelectedId"":""legacy-listener"",""Listeners"":[{""Id"":""legacy-listener"",""Name"":""旧听者"",""RecommendedModelId"":""basic"",""Report"":""旧定位报告"",""Models"":[{""FilePath"":"""",""Sha256"":"""",""Source"":""内置""}]}]}"
        File.WriteAllText(store, legacy)
        Dim library As New HrtfLibrary(store)
        Check(library.Current.Report = "旧定位报告" AndAlso library.Current.AbxReport = "", "旧档案缺少 ABX 字段")
        library.SaveReport("仅 ABX 报告")
        library = New HrtfLibrary(store)
        Check(library.Current.Report = "旧定位报告" AndAlso library.Current.AbxReport = "仅 ABX 报告", "ABX 不得覆盖定位报告")
    End Sub

    Private Sub TestFailedWrite(root As String)
        Dim store = Path.Combine(root, "locked.json")
        Dim library As New HrtfLibrary(store)
        Dim listener = library.AddListener("写入前")
        Using locked As New FileStream(store, FileMode.Open, FileAccess.Read, FileShare.Read)
            Try
                library.RenameListener(listener.Id, "写入后")
                Throw New Exception("锁定档案应拒绝替换")
            Catch ex As Exception When TypeOf ex Is IOException OrElse TypeOf ex Is UnauthorizedAccessException
                ' Windows 对禁止共享删除的目标可能返回共享冲突或拒绝访问。
            End Try
        End Using
        Dim reloaded As New HrtfLibrary(store)
        Check(library.Current.Name = "写入前" AndAlso reloaded.Current.Name = "写入前", "替换失败保留内存及磁盘原档案")
        Const future As String = "{""Version"":99}"
        File.WriteAllText(store, future)
        Reject(Of InvalidDataException)(Sub()
                                            Dim unsupported As New HrtfLibrary(store)
                                        End Sub)
        Check(File.ReadAllText(store) = future, "拒绝覆盖未来版本")
    End Sub

    Private Sub Check(condition As Boolean, label As String)
        If Not condition Then Throw New Exception("HRTF 听者库回归失败：" & label)
    End Sub

    Private Sub Reject(Of T As Exception)(action As Action)
        Try
            action()
        Catch ex As Exception When TypeOf ex Is T
            Return
        End Try
        Throw New Exception("预计抛出 " & GetType(T).Name)
    End Sub
End Module
