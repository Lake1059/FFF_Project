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
        Dim highlightedModel As HrtfModel = Nothing
        Using window As New HrtfProfiles(Function() IntPtr.Zero)
            window.Size = New Size(980, 720)
            Dim field = window.GetType().GetField("_report", BindingFlags.NonPublic Or BindingFlags.Instance)
            Check(field IsNot Nothing, "窗口报告控件")
            Dim box = TryCast(field.GetValue(window), LakeUI.ModernTextBox)
            Check(box IsNot Nothing AndAlso box.MultiLine AndAlso box.ReadOnly, "报告区应使用只读多行 LakeUI 文本框")
            Dim checksField = window.GetType().GetField("_modelChecks", BindingFlags.NonPublic Or BindingFlags.Instance)
            Check(checksField IsNot Nothing, "模型勾选列表字段")
            Dim checks = TryCast(checksField.GetValue(window), List(Of LakeUI.ModernCheckBox))
            Check(checks IsNot Nothing AndAlso checks.Count > 0, "模型勾选列表应至少包含内置模型")
            Dim sourceField = window.GetType().GetField("_source", BindingFlags.NonPublic Or BindingFlags.Instance)
            Check(sourceField IsNot Nothing, "模型来源编辑框字段")
            Dim sourceBox = TryCast(sourceField.GetValue(window), LakeUI.ModernTextBox)
            Check(sourceBox IsNot Nothing, "模型来源编辑框")
            highlightedModel = TryCast(checks(0).Tag, HrtfModel)
            Dim highlightMethod = window.GetType().GetMethod("SetHighlightedModel", BindingFlags.NonPublic Or BindingFlags.Instance)
            Check(highlightedModel IsNot Nothing AndAlso highlightMethod IsNot Nothing, "模型高亮方法与模型")
            highlightMethod.Invoke(window, New Object() {highlightedModel, True})
            Dim highlightedField = window.GetType().GetField("_highlightedModel", BindingFlags.NonPublic Or BindingFlags.Instance)
            Check(highlightedField IsNot Nothing AndAlso highlightedField.GetValue(window) Is highlightedModel, "模型高亮与参测勾选状态独立")
            sourceBox.Text = "编辑中的来源"
            Dim before = checks(0).Checked
            checks(0).Checked = Not before
            Check(sourceBox.Text = "编辑中的来源", "勾选参测模型不得覆盖编辑中的来源")
            highlightMethod.Invoke(window, New Object() {highlightedModel, True})
            Check(sourceBox.Text = "编辑中的来源", "重复选择同一高亮模型不得覆盖编辑中的来源")
            Check(window.SelectedModel Is Nothing, "高亮模型不得提前写入草稿输出")
            box.Text = merged
            window.Show()
            Application.DoEvents()

            checks(0).Focus()
            Check(checks(0).Focused, "模型复选框可通过 Tab 焦点接收键盘输入")
            Dim checkedBeforeKeys = checks(0).Checked
            Check(DispatchCommandKey(window, Keys.Space) AndAlso checks(0).Checked <> checkedBeforeKeys,
                  "模型复选框 Space 应切换参测状态")
            Check(DispatchCommandKey(window, Keys.Enter) AndAlso checks(0).Checked = checkedBeforeKeys,
                  "模型复选框 Enter 应切换参测状态")

            Dim tabTargetBefore = FindFocusedControl(window)
            Check(DispatchDialogKey(window, Keys.Tab), "档案窗口应处理 Tab 导航")
            Check(FindFocusedControl(window) IsNot Nothing AndAlso FindFocusedControl(window) IsNot tabTargetBefore,
                  "Tab 应将焦点移至下一个控件")

            Using bitmap As New Bitmap(window.ClientSize.Width, window.ClientSize.Height)
                window.DrawToBitmap(bitmap, New Rectangle(0, 0, bitmap.Width, bitmap.Height))
                bitmap.Save(Path.Combine(Path.GetTempPath(), "3FP-HrtfProfiles.png"))
            End Using
            Dim listenersField = window.GetType().GetField("_listeners", BindingFlags.NonPublic Or BindingFlags.Instance)
            Dim listeners = TryCast(listenersField.GetValue(window), LakeUI.ModernComboBox)
            Check(listeners IsNot Nothing, "档案听者下拉框")
            listeners.Focus()
            Check(DispatchCommandKey(window, Keys.Escape) AndAlso window.IsDisposed,
                  "子控件焦点下的 Esc 应关闭档案窗口")
        End Using

        Using applyWindow As New HrtfProfiles(Function() IntPtr.Zero)
            Dim applyButton = FindButton(applyWindow, "将高亮模型写入草稿")
            Check(applyButton IsNot Nothing, "档案草稿按钮")
            Dim enterDispatched = False
            Dim applyFocused = False
            AddHandler applyWindow.Shown, Sub()
                                              applyButton.Focus()
                                              applyFocused = applyButton.Focused
                                              enterDispatched = DispatchCommandKey(applyWindow, Keys.Enter)
                                          End Sub
            applyWindow.ShowDialog()
            Check(applyFocused, "草稿按钮可获得 Tab 焦点")
            Check(enterDispatched, "草稿按钮 Enter 应被本地键盘适配处理")
            Check(applyWindow.SelectedModel IsNot Nothing, "草稿按钮 Enter 应执行草稿选择")
            Check(applyWindow.DialogResult = DialogResult.OK AndAlso Not applyWindow.Visible,
                  "草稿按钮 Enter 应完成并关闭档案窗口")
        End Using

        Using closeWindow As New HrtfProfiles(Function() IntPtr.Zero)
            Dim closeButton = FindButton(closeWindow, "关闭")
            Check(closeButton IsNot Nothing, "档案关闭按钮")
            Dim spaceDispatched = False
            AddHandler closeWindow.Shown, Sub()
                                              closeButton.Focus()
                                              spaceDispatched = DispatchCommandKey(closeWindow, Keys.Space)
                                          End Sub
            closeWindow.ShowDialog()
            Check(spaceDispatched AndAlso closeWindow.DialogResult = DialogResult.Cancel AndAlso Not closeWindow.Visible,
                  "关闭按钮 Space 应关闭档案窗口")
        End Using

        Dim candidateModel As New HrtfModel With {
            .FilePath = "candidate.sofa",
            .Sha256 = New String("A"c, 64)}
        Using quiz As New HrtfQuiz(Function() IntPtr.Zero, {highlightedModel, candidateModel}, False)
            Dim answersField = quiz.GetType().GetField("answers", BindingFlags.NonPublic Or BindingFlags.Instance)
            Check(answersField IsNot Nothing, "盲测答案字段")
            Dim answers = TryCast(answersField.GetValue(quiz), LakeUI.ModernCheckBox())
            Check(answers IsNot Nothing AndAlso answers.Length > 1 AndAlso
                  answers.All(Function(a) a.CheckMode = LakeUI.ModernCheckBox.CheckModeEnum.RadioButton),
                  "盲测答案使用 LakeUI 单选模式")
            Check(answers(0).Parent Is answers(1).Parent, "同一答案组共享单选父容器")
            answers(0).Checked = True
            answers(1).Checked = True
            Check(Not answers(0).Checked AndAlso answers(1).Checked, "同一答案组应互斥")
            Dim ratingsField = quiz.GetType().GetField("ratings", BindingFlags.NonPublic Or BindingFlags.Instance)
            Check(ratingsField IsNot Nothing, "盲测评分字段")
            Dim ratings = TryCast(ratingsField.GetValue(quiz), LakeUI.ModernCheckBox())
            Check(ratings IsNot Nothing AndAlso ratings.Length > 1, "定位测试应有独立评分组")
            ratings(0).Checked = True
            Check(answers(1).Checked, "评分组勾选不得清除答案组")
            ratings(1).Checked = True
            Check(Not ratings(0).Checked AndAlso ratings(1).Checked AndAlso answers(1).Checked, "评分组内部互斥且与答案组隔离")

            Dim heardField = quiz.GetType().GetField("heard", BindingFlags.NonPublic Or BindingFlags.Instance)
            Dim heard = TryCast(heardField.GetValue(quiz), Boolean())
            Check(heard IsNot Nothing, "盲测试听状态")
            Array.Fill(heard, True)
            quiz.GetType().GetField("busy", BindingFlags.NonPublic Or BindingFlags.Instance).SetValue(quiz, False)
            quiz.GetType().GetMethod("UpdateButtons", BindingFlags.NonPublic Or BindingFlags.Instance).Invoke(quiz, Nothing)

            quiz.ActiveControl = answers(0)
            Check(DispatchCommandKey(quiz, Keys.Space) AndAlso answers(0).Checked,
                  "答案单选框 Space 应选择答案")
            quiz.ActiveControl = answers(1)
            Check(DispatchCommandKey(quiz, Keys.Enter) AndAlso answers(1).Checked AndAlso Not answers(0).Checked,
                  "答案单选框 Enter 应选择答案并保持单选互斥")
            quiz.ActiveControl = ratings(0)
            Check(DispatchCommandKey(quiz, Keys.Space) AndAlso ratings(0).Checked AndAlso answers(1).Checked,
                  "评分单选框 Space 应选择评分且不影响答案组")
            quiz.ActiveControl = ratings(1)
            Check(DispatchCommandKey(quiz, Keys.Enter) AndAlso ratings(1).Checked AndAlso Not ratings(0).Checked AndAlso answers(1).Checked,
                  "评分单选框 Enter 应保持组内互斥和组间隔离")

            Dim submit = TryCast(quiz.GetType().GetField("submitButton", BindingFlags.NonPublic Or BindingFlags.Instance).GetValue(quiz), LakeUI.ModernButton)
            Check(submit IsNot Nothing, "盲测提交按钮")
            quiz.ActiveControl = submit
            Check(DispatchCommandKey(quiz, Keys.Enter) AndAlso Not answers.Any(Function(a) a.Checked) AndAlso
                  Not ratings.Any(Function(r) r.Checked), "提交按钮 Enter 应提交并进入下一题")

            quiz.ActiveControl = answers(0)
            Check(DispatchCommandKey(quiz, Keys.Escape) AndAlso quiz.IsDisposed AndAlso
                  CBool(quiz.GetType().GetField("released", BindingFlags.NonPublic Or BindingFlags.Instance).GetValue(quiz)),
                  "子控件焦点下的 Esc 应退出盲测并释放试听")
        End Using
    End Sub

    Private Function DispatchCommandKey(form As Form, key As Keys) As Boolean
        Dim method = form.GetType().GetMethod("ProcessCmdKey", BindingFlags.NonPublic Or BindingFlags.Instance)
        Check(method IsNot Nothing, "表单键盘命令入口")
        Dim keyMessage As Message = Message.Create(form.Handle, &H100, New IntPtr(CInt(key)), IntPtr.Zero)
        Dim arguments As Object() = {keyMessage, key}
        Return CBool(method.Invoke(form, arguments))
    End Function

    Private Function DispatchDialogKey(form As Form, key As Keys) As Boolean
        Dim method = form.GetType().GetMethod("ProcessDialogKey", BindingFlags.NonPublic Or BindingFlags.Instance)
        Check(method IsNot Nothing, "表单对话键入口")
        Return CBool(method.Invoke(form, New Object() {key}))
    End Function

    Private Function FindFocusedControl(parent As Control) As Control
        For Each child As Control In parent.Controls
            If child.Focused Then Return child
            If child.ContainsFocus Then
                Dim nested = FindFocusedControl(child)
                If nested IsNot Nothing Then Return nested
            End If
        Next
        Return Nothing
    End Function

    Private Function FindButton(parent As Control, caption As String) As LakeUI.ModernButton
        For Each child As Control In parent.Controls
            If TypeOf child Is LakeUI.ModernButton AndAlso child.Text = caption Then Return DirectCast(child, LakeUI.ModernButton)
            Dim nested = FindButton(child, caption)
            If nested IsNot Nothing Then Return nested
        Next
        Return Nothing
    End Function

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
