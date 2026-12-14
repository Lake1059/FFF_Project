Option Strict On
Option Infer On

Imports System.Drawing
Imports System.IO
Imports System.Linq
Imports System.Reflection
Imports System.Text.Json
Imports System.Windows.Forms
Imports FFF.Player

Friend Module HrtfIntegrationTests
    Public Function Run() As Integer
        Try
            Dim root = Directory.CreateTempSubdirectory("3FP-HrtfIntegration-")
            Try
                CheckResults(root.FullName)
            Finally
                root.Delete(recursive:=True)
            End Try
            Console.WriteLine("HRTF 试验报告持久化与模型失效测试通过。")
            Return 0
        Catch ex As Exception
            Console.Error.WriteLine(ex.ToString())
            Return 1
        End Try
    End Function

    Private Sub CheckResults(root As String)
        Dim store = Path.Combine(root, "listeners.json")
        Dim library As New HrtfLibrary(store)
        Dim originalListener = library.Current.Id
        Dim listener = library.AddListener("试验听者")
        ' 仅验证内容身份和试验流程，无需原生 SOFA 解码器或音频设备。
        Dim sofa = Path.Combine(root, "候选.sofa")
        Dim content As Byte() = {1, 2, 3, 4}
        File.WriteAllBytes(sofa, content)
        Dim candidate = library.ImportSofa(sofa, "定位试验")

        Dim trials As New HrtfTrials(library.Models.Select(Function(model) model.Id))
        For i = 1 To trials.Total
            Dim direction = trials.CurrentDirection
            If trials.CurrentModelId = HrtfLibrary.BasicId Then direction = direction Xor 2
            trials.Submit(direction, 4)
        Next
        Check(trials.IsFinished AndAlso trials.Completed = 32 AndAlso trials.RecommendedId = candidate.Id,
              "初筛与独立复核未选中候选模型")
        library.SaveResult(trials.RecommendedId, trials.Report())
        library = New HrtfLibrary(store)
        Check(library.Current.Id = listener.Id AndAlso library.Current.Report = trials.Report() AndAlso
              library.Current.RecommendedModelId = candidate.Id, "定位结果重载")

        Dim abx As New HrtfAbx(HrtfLibrary.BasicId, library.Current.RecommendedModelId)
        For i = 1 To abx.Total
            abx.Submit((abx.ModelX = abx.ModelA) = (i <= 11))
        Next
        Check(abx.IsFinished AndAlso abx.Correct = 11 AndAlso abx.PValue > 0.05, "ABX 未达显著性场景")
        library.SaveReport(abx.Report())
        library.SelectListener(originalListener)
        Check(library.Current.Report = "" AndAlso library.Current.AbxReport = "" AndAlso Not library.VerifyModel(candidate.Id),
              "报告与模型应按听者隔离")
        library.SelectListener(listener.Id)
        library = New HrtfLibrary(store)
        Check(library.Current.Report = trials.Report() AndAlso library.Current.AbxReport = abx.Report() AndAlso
              library.Current.RecommendedModelId = candidate.Id AndAlso library.VerifyModel(candidate.Id),
              "ABX 复测应另存报告且不改变定位报告与推荐")
        Dim output = Path.Combine(root, "report.json")
        library.Export(output)
        Using doc = JsonDocument.Parse(File.ReadAllText(output))
            Check(doc.RootElement.GetProperty("RecommendedModelId").GetString() = candidate.Id AndAlso
                  doc.RootElement.GetProperty("Report").GetString() = trials.Report() AndAlso
                  doc.RootElement.GetProperty("AbxReport").GetString() = abx.Report(), "导出完整试验结果")
        End Using
        CheckProfileWindow()

        ' 同路径、同长度的新内容不得继承旧试验结果。
        File.WriteAllBytes(sofa, New Byte() {1, 2, 3, 5})
        Dim replacement = library.ImportSofa(sofa)
        Check(replacement.Id <> candidate.Id AndAlso library.VerifyModel(replacement.Id), "替换内容应生成独立模型")
        CheckInvalid(library, candidate.Id, trials.Report(), abx.Report())
        File.Delete(sofa)
        library = New HrtfLibrary(store)
        CheckInvalid(library, candidate.Id, trials.Report(), abx.Report())
        Check(Not library.VerifyModel(replacement.Id), "文件缺失后新模型仍然可用")

        Dim restored = Path.Combine(root, "恢复.sofa")
        File.WriteAllBytes(restored, content)
        Check(library.ImportSofa(restored).Id = candidate.Id, "相同内容重新绑定")
        library = New HrtfLibrary(store)
        Check(library.VerifyModel(candidate.Id) AndAlso library.Current.RecommendedModelId = candidate.Id AndAlso
              library.Current.Report = trials.Report() AndAlso library.Current.AbxReport = abx.Report(),
              "恢复原始内容后推荐与报告不一致")
        library.RemoveModel(candidate.Id)
        library = New HrtfLibrary(store)
        Check(library.Current.RecommendedModelId = HrtfLibrary.BasicId AndAlso
              library.Current.Report = trials.Report() AndAlso library.Current.AbxReport = abx.Report() AndAlso
              File.Exists(restored), "移除推荐模型应回退到内置模型并保留历史报告和源文件")
    End Sub

    ' 听者与模型窗口：报告区按顺序合并定位报告与 ABX 报告，窗口本身可构建并截图留证。
    Private Sub CheckProfileWindow()
        Dim listener As New HrtfListener With {.Report = "定位报告甲", .AbxReport = "ABX 报告乙"}
        Dim merged = HrtfProfiles.报告文本(listener)
        Check(merged = "定位报告甲" & Environment.NewLine & Environment.NewLine & "ABX 报告乙", "报告区合并两类报告")
        Check(HrtfProfiles.报告文本(New HrtfListener()) = "尚未完成测试。", "空报告提示")
        Using window As New HrtfProfiles(Function() IntPtr.Zero)
            window.Size = New Size(980, 720)
            Dim field = window.GetType().GetField("_report", BindingFlags.NonPublic Or BindingFlags.Instance)
            Check(field IsNot Nothing, "窗口报告控件")
            Dim box = TryCast(field.GetValue(window), TextBox)
            Check(box IsNot Nothing, "窗口报告控件类型")
            box.Text = merged
            window.Show()
            Application.DoEvents()
            Using bitmap As New Bitmap(window.ClientSize.Width, window.ClientSize.Height)
                window.DrawToBitmap(bitmap, New Rectangle(0, 0, bitmap.Width, bitmap.Height))
                bitmap.Save(Path.Combine(Path.GetTempPath(), "3FP-HrtfProfiles.png"))
            End Using
            window.Close()
        End Using
    End Sub

    Private Sub CheckInvalid(library As HrtfLibrary, id As String, report As String, abxReport As String)
        Check(Not library.VerifyModel(id), "失效模型仍通过校验")
        Try
            library.SaveResult(id, "不应写入")
        Catch ex As InvalidOperationException
            Check(library.Current.RecommendedModelId = id AndAlso library.Current.Report = report AndAlso
                  library.Current.AbxReport = abxReport, "拒绝写入后应保留原始推荐身份和两类报告")
            Return
        End Try
        Throw New InvalidOperationException("失效模型仍可写入推荐结果")
    End Sub

    Private Sub Check(condition As Boolean, message As String)
        If Not condition Then Throw New InvalidOperationException(message)
    End Sub
End Module
