Option Strict On
Option Infer On

Imports System.Drawing
Imports System.Linq
Imports System.Windows.Forms
Imports LakeUI

Friend NotInheritable Class HrtfProfiles
    Inherits Form

    Private Shared ReadOnly Background As Color = Color.FromArgb(24, 24, 24)
    Private Shared ReadOnly Surface As Color = Color.FromArgb(32, 32, 32)
    Private Shared ReadOnly Ink As Color = Color.FromArgb(220, 220, 220)
    Private Shared ReadOnly Muted As Color = Color.FromArgb(160, 160, 160)
    Private Shared ReadOnly Accent As Color = Color.OliveDrab
    Private Shared ReadOnly AccentBright As Color = Color.YellowGreen
    Private Shared ReadOnly HoverSurface As Color = Color.FromArgb(40, 220, 220, 220)
    Private Shared ReadOnly PressedSurface As Color = Color.FromArgb(80, 220, 220, 220)

    Private ReadOnly _getPlayer As Func(Of IntPtr)
    Private ReadOnly _library As New HrtfLibrary()
    Private ReadOnly _listeners As New ModernComboBox With {.Width = 190, .Height = 32, .AccessibleName = "当前听者"}
    Private ReadOnly _name As New ModernTextBox With {.Width = 170, .Height = 32, .WaterText = "听者名称", .AccessibleName = "听者名称"}
    Private ReadOnly _models As New FlowLayoutPanel With {
        .Dock = DockStyle.Fill, .FlowDirection = FlowDirection.TopDown, .WrapContents = False,
        .AutoScroll = True, .AccessibleName = "测试模型", .Padding = New Padding(8), .Margin = Padding.Empty}
    Private ReadOnly _modelChecks As New List(Of ModernCheckBox)()
    Private ReadOnly _source As New ModernTextBox With {.Width = 270, .Height = 32, .WaterText = "来源、授权或备注", .AccessibleName = "来源备注"}
    Private ReadOnly _details As New ModernTextBox With {.Dock = DockStyle.Fill, .MultiLine = True, .ReadOnly = True, .AccessibleName = "模型路径和指纹"}
    Private ReadOnly _report As New ModernTextBox With {.Dock = DockStyle.Fill, .MultiLine = True, .ReadOnly = True, .AccessibleName = "测试报告"}
    Private ReadOnly _recommendation As New Label With {.Dock = DockStyle.Fill, .AutoEllipsis = True, .TextAlign = ContentAlignment.MiddleLeft}
    Private ReadOnly _saveSource As ModernButton
    Private ReadOnly _remove As ModernButton
    Private _refreshing As Boolean
    Private _highlightedModel As HrtfModel

    <System.ComponentModel.DesignerSerializationVisibility(System.ComponentModel.DesignerSerializationVisibility.Hidden)>
    Friend Property SelectedModel As HrtfModel

    Friend Sub New(getPlayer As Func(Of IntPtr))
        _getPlayer = getPlayer
        Text = "声航  ·  听者与 HRTF 模型"
        StartPosition = FormStartPosition.CenterParent
        ShowInTaskbar = False
        AutoScaleMode = AutoScaleMode.Dpi
        BackColor = Background
        ForeColor = Ink
        Font = New Font("Microsoft YaHei UI", 9.5F)
        ClientSize = New Size(960, 680)
        MinimumSize = New Size(840, 580)

        StyleCombo(_listeners)
        StyleTextBox(_name, False)
        StyleTextBox(_source, False)
        StyleTextBox(_details, True)
        StyleTextBox(_report, True)
        _models.BackColor = Surface
        _models.ForeColor = Ink
        _recommendation.ForeColor = AccentBright
        _recommendation.Padding = New Padding(4, 0, 4, 0)

        Dim grid As New TableLayoutPanel With {
            .Dock = DockStyle.Fill, .ColumnCount = 1, .RowCount = 9,
            .Padding = New Padding(16), .BackColor = Background}
        grid.ColumnStyles.Add(New ColumnStyle(SizeType.Percent, 100.0F))
        grid.RowStyles.Add(New RowStyle(SizeType.AutoSize))
        grid.RowStyles.Add(New RowStyle(SizeType.AutoSize))
        grid.RowStyles.Add(New RowStyle(SizeType.Percent, 24.0F))
        grid.RowStyles.Add(New RowStyle(SizeType.AutoSize))
        grid.RowStyles.Add(New RowStyle(SizeType.Percent, 13.0F))
        grid.RowStyles.Add(New RowStyle(SizeType.AutoSize))
        grid.RowStyles.Add(New RowStyle(SizeType.AutoSize))
        grid.RowStyles.Add(New RowStyle(SizeType.Percent, 28.0F))
        grid.RowStyles.Add(New RowStyle(SizeType.AutoSize))

        _saveSource = CommandButton("保存备注", AddressOf SaveSource, width:=104)
        _remove = CommandButton("移除模型", AddressOf RemoveCurrent, width:=104)
        Dim dismiss = CommandButton("关闭", Sub() DialogResult = DialogResult.Cancel, width:=82)

        grid.Controls.Add(Bar(Hint("听者"), _listeners, _name,
                              CommandButton("新增", AddressOf AddProfile, width:=72),
                              CommandButton("改名", AddressOf RenameProfile, width:=72),
                              CommandButton("删除听者", AddressOf DeleteProfile, width:=104)), 0, 0)
        grid.Controls.Add(Bar(Hint("勾选参加测试的模型。自动匹配含默认模型共 2–6 个，ABX 任选两个。")), 0, 1)
        _models.MinimumSize = New Size(0, 118)
        grid.Controls.Add(_models, 0, 2)
        grid.Controls.Add(Bar(CommandButton("导入 SOFA", AddressOf ImportModel, width:=104), _remove, _source,
                              _saveSource, CommandButton("重新校验", AddressOf CheckCurrent, width:=104)), 0, 3)
        _details.MinimumSize = New Size(0, 70)
        grid.Controls.Add(_details, 0, 4)
        grid.Controls.Add(Bar(CommandButton("自动匹配", Sub() RunQuiz(False), primary:=True, width:=104),
                              CommandButton("ABX 盲测", Sub() RunQuiz(True), width:=104),
                              Hint("自动匹配写入推荐；ABX 报告单独保存，不覆盖定位报告。")), 0, 5)
        _recommendation.MinimumSize = New Size(0, 28)
        grid.Controls.Add(_recommendation, 0, 6)
        _report.MinimumSize = New Size(0, 126)
        grid.Controls.Add(_report, 0, 7)
        grid.Controls.Add(Bar(CommandButton("将高亮模型写入草稿", AddressOf ApplyDraft, primary:=True, width:=174),
                              CommandButton("导出当前档案", AddressOf ExportProfile, width:=116), dismiss), 0, 8)
        Controls.Add(grid)

        AddHandler _listeners.SelectedIndexChanged, Sub()
                                                    If Not _refreshing Then PerformAction(AddressOf ChangeProfile)
                                                End Sub
        RefreshProfile()
    End Sub

    Private Shared Sub StyleCombo(combo As ModernComboBox)
        combo.BackColor = Color.Transparent
        combo.BackColor1 = Surface
        combo.BorderColor = Color.Transparent
        combo.BorderRadius = 5
        combo.BorderSize = 0
        combo.DropDownHoverColor = HoverSurface
        combo.DropDownSelectedColor = Accent
        combo.DropDownSelectedForeColor = Ink
        combo.ForeColor = Ink
        combo.HoverBackColor1 = HoverSurface
        combo.Padding = New Padding(10, 0, 10, 0)
        combo.SelectionColor = Accent
        combo.WaterTextForeColor = Muted
    End Sub

    Private Shared Sub StyleTextBox(box As ModernTextBox, multiLine As Boolean)
        box.BackColor = Color.Transparent
        box.BackColor1 = Surface
        box.BorderColor = Color.Transparent
        box.BorderColorFocus = HoverSurface
        box.BorderRadius = 5
        box.CaretColor = Ink
        box.ForeColor = Ink
        box.MultiLine = multiLine
        box.Padding = If(multiLine, New Padding(10, 8, 10, 8), New Padding(10, 0, 10, 0))
        box.SelectionColor = Accent
        box.WaterTextForeColor = Muted
    End Sub

    Private Shared Function Bar(ParamArray items As Control()) As FlowLayoutPanel
        Dim row As New FlowLayoutPanel With {
            .Dock = DockStyle.Fill, .AutoSize = True, .WrapContents = False,
            .Margin = Padding.Empty, .Padding = New Padding(0, 2, 0, 2), .BackColor = Color.Transparent}
        row.Controls.AddRange(items)
        Return row
    End Function

    Private Shared Function Hint(caption As String) As Label
        Return New Label With {
            .AutoSize = True, .Text = caption, .Margin = New Padding(4, 8, 8, 8),
            .ForeColor = Muted, .BackColor = Color.Transparent}
    End Function

    Private Function CommandButton(caption As String, action As Action,
                                   Optional primary As Boolean = False, Optional width As Integer = 0) As ModernButton
        If width <= 0 Then width = Math.Max(84, 24 + caption.Length * 14)
        Dim button As New KeyboardActivatableButton With {
            .AutoSize = False, .Size = New Size(width, 32), .BackColor = Color.Transparent,
            .BackColor1 = If(primary, Accent, Surface), .BorderColor = Color.Transparent,
            .BorderRadius = 5, .BorderSize = 0, .ForeColor = If(primary, Color.White, Ink),
            .HoverBackColor1 = If(primary, AccentBright, HoverSurface),
            .PressedBackColor1 = If(primary, Accent, PressedSurface), .Margin = New Padding(2),
            .Text = caption, .TabStop = True}
        AddHandler button.Click, Sub() PerformAction(action)
        Return button
    End Function

    Private Function ModelCheck(model As HrtfModel, isChecked As Boolean) As ModernCheckBox
        Dim check As New ModernCheckBox With {
            .AutoSize = True, .BackColor = Color.Transparent, .BoxBorderRadius = 5,
            .BoxBorderSize = 0, .BoxCheckedBackColor = Accent, .BoxInnerPadding = 6,
            .BoxSize = 22, .BoxTextSpacing = 8, .BoxUncheckedBackColor = HoverSurface,
            .Checked = isChecked, .ClickAnywhere = True, .ForeColor = Ink,
            .Margin = New Padding(4, 3, 4, 3), .Tag = model, .Text = model.Name}
        AddHandler check.Click, Sub()
                                      Dim updateDetails = _highlightedModel Is Nothing OrElse _highlightedModel.Id <> model.Id
                                      SetHighlightedModel(model, updateDetails)
                                   End Sub
        AddHandler check.CheckedChanged, Sub() ApplyHighlightVisual(check)
        ApplyHighlightVisual(check)
        Return check
    End Function

    Private Sub SetHighlightedModel(model As HrtfModel, updateDetails As Boolean)
        Dim changed = _highlightedModel Is Nothing OrElse _highlightedModel.Id <> model.Id
        _highlightedModel = model
        For Each check In _modelChecks
            ApplyHighlightVisual(check)
        Next
        If updateDetails AndAlso changed Then ShowDetails()
    End Sub

    Private Sub ApplyHighlightVisual(check As ModernCheckBox)
        Dim model = TryCast(check.Tag, HrtfModel)
        Dim active = model IsNot Nothing AndAlso _highlightedModel IsNot Nothing AndAlso
                     model.Id = _highlightedModel.Id
        check.BackColor = If(active, Color.FromArgb(32, 107, 142, 35), Color.Transparent)
        check.BoxBorderColor = If(active, AccentBright, Color.Transparent)
        check.BoxBorderSize = If(active, 1, 0)
    End Sub

    Private Sub PerformAction(action As Action)
        Try
            action()
        Catch ex As Exception
            MessageBox.Show(Me, ex.Message, Text, MessageBoxButtons.OK, MessageBoxIcon.Warning)
        End Try
    End Sub

    Private Sub RefreshProfile(Optional highlight As String = Nothing, Optional keepChecks As Boolean = False)
        _refreshing = True
        Try
            Dim profile = _library.Current
            Dim checkedIds = _modelChecks.Where(Function(c) c.Checked).
                Select(Function(c) DirectCast(c.Tag, HrtfModel).Id).ToHashSet()
            Dim previousId = If(_highlightedModel Is Nothing, Nothing, _highlightedModel.Id)
            Dim highlightId = If(highlight, profile.RecommendedModelId)

            _listeners.Items.Clear()
            For Each listener In _library.Listeners
                Dim index = _listeners.Items.Count
                _listeners.Items.Add(listener.Name)
                If listener.Id = profile.Id Then _listeners.SelectedIndex = index
            Next
            _name.Text = profile.Name

            _models.SuspendLayout()
            Try
                For Each oldCheck In _modelChecks.ToArray()
                    _models.Controls.Remove(oldCheck)
                    oldCheck.Dispose()
                Next
                _modelChecks.Clear()
                _models.Controls.Clear()
                Dim selected As HrtfModel = Nothing
                Dim recommended As HrtfModel = Nothing
                For Each model In profile.Models
                    If model.Id = profile.RecommendedModelId Then recommended = model
                    Dim shouldCheck = If(keepChecks, checkedIds.Contains(model.Id), model.Id = HrtfLibrary.BasicId)
                    Dim check = ModelCheck(model, shouldCheck)
                    _modelChecks.Add(check)
                    _models.Controls.Add(check)
                    If model.Id = highlightId OrElse (selected Is Nothing AndAlso model.Id = previousId) Then selected = model
                Next
                _highlightedModel = If(selected, If(recommended, profile.Models.FirstOrDefault()))
                If _highlightedModel IsNot Nothing Then
                    SetHighlightedModel(_highlightedModel, False)
                    Dim selectedCheck = _modelChecks.FirstOrDefault(Function(c) DirectCast(c.Tag, HrtfModel).Id = _highlightedModel.Id)
                    If selectedCheck IsNot Nothing Then selectedCheck.Focus()
                End If
                _recommendation.Text = If(recommended Is Nothing,
                                          "当前推荐    尚未完成自动匹配。",
                                          $"当前推荐    {recommended.Name}    ·    测试报告")
            Finally
                _models.ResumeLayout()
            End Try
            _report.Text = 报告文本(profile)
            ShowDetails()
            UpdateTabOrder()
        Finally
            _refreshing = False
        End Try
    End Sub

    Private Sub UpdateTabOrder()
        Dim index = 0
        AssignTabOrder(Me, index)
    End Sub

    Private Shared Sub AssignTabOrder(parent As Control, ByRef index As Integer)
        For Each child As Control In parent.Controls
            If TypeOf child Is ModernButton OrElse TypeOf child Is ModernTextBox OrElse
               TypeOf child Is ModernComboBox OrElse TypeOf child Is ModernCheckBox Then
                child.TabIndex = index
                index += 1
            End If
            If child.HasChildren Then AssignTabOrder(child, index)
        Next
    End Sub

    ' 定位报告与 ABX 复测报告分开保存，界面按出现顺序合并展示。
    Friend Shared Function 报告文本(profile As HrtfListener) As String
        Dim sections As New List(Of String)()
        If Not String.IsNullOrWhiteSpace(profile.Report) Then sections.Add(profile.Report)
        If Not String.IsNullOrWhiteSpace(profile.AbxReport) Then sections.Add(profile.AbxReport)
        Return If(sections.Count = 0, "尚未完成测试。", String.Join(Environment.NewLine & Environment.NewLine, sections))
    End Function

    Private Sub ChangeProfile()
        Dim index = _listeners.SelectedIndex
        If index < 0 OrElse index >= _library.Listeners.Count Then Return
        Dim listener = _library.Listeners(index)
        Try
            _library.SelectListener(listener.Id)
        Finally
            RefreshProfile()
        End Try
    End Sub

    Private Sub AddProfile()
        _library.AddListener(_name.Text)
        RefreshProfile()
    End Sub

    Private Sub RenameProfile()
        _library.RenameListener(_library.Current.Id, _name.Text)
        RefreshProfile(CurrentModel().Id, True)
    End Sub

    Private Sub DeleteProfile()
        Dim profile = _library.Current
        If MessageBox.Show(Me, $"删除听者「{profile.Name}」及其测试报告？原始 SOFA 文件将保留。", Text,
                           MessageBoxButtons.YesNo, MessageBoxIcon.Warning, MessageBoxDefaultButton.Button2) <> DialogResult.Yes Then Return
        _library.RemoveListener(profile.Id)
        RefreshProfile()
    End Sub

    Private Function CurrentModel() As HrtfModel
        If _highlightedModel Is Nothing Then Throw New InvalidOperationException("请先选择一个模型。")
        Return _highlightedModel
    End Function

    Private Function CheckedModels() As List(Of HrtfModel)
        Return _modelChecks.Where(Function(c) c.Checked).
            Select(Function(c) DirectCast(c.Tag, HrtfModel)).ToList()
    End Function

    Private Sub SetModelChecked(id As String, value As Boolean)
        Dim check = _modelChecks.FirstOrDefault(Function(c) DirectCast(c.Tag, HrtfModel).Id = id)
        If check IsNot Nothing Then check.Checked = value
    End Sub

    Private Sub ShowDetails()
        If _highlightedModel Is Nothing Then
            _remove.Enabled = False
            _saveSource.Enabled = False
            _source.Enabled = False
            _source.Text = String.Empty
            _details.Text = String.Empty
            Return
        End If
        Dim model = _highlightedModel
        Dim builtIn = model.Id = HrtfLibrary.BasicId
        _remove.Enabled = Not builtIn
        _saveSource.Enabled = Not builtIn
        _source.Enabled = Not builtIn
        _source.Text = model.Source
        _details.Text = If(builtIn, "默认参数模型  ·  内置，无需外部文件。", model.FilePath & vbCrLf & "SHA256   " & model.Sha256)
    End Sub

    Private Sub ImportModel()
        Using picker As New OpenFileDialog With {.Filter = "SOFA 文件 (*.sofa)|*.sofa", .Title = "绑定本地 SOFA 文件"}
            If picker.ShowDialog(Me) <> DialogResult.OK Then Return
            Dim model = _library.ImportSofa(picker.FileName)
            RefreshProfile(model.Id, True)
            SetModelChecked(model.Id, True)
        End Using
    End Sub

    Private Sub RemoveCurrent()
        Dim model = CurrentModel()
        If MessageBox.Show(Me, $"解除「{model.Name}」的绑定？原始文件将保留。", Text,
                           MessageBoxButtons.YesNo, MessageBoxIcon.Question) <> DialogResult.Yes Then Return
        _library.RemoveModel(model.Id)
        RefreshProfile(keepChecks:=True)
    End Sub

    Private Sub SaveSource()
        Dim id = CurrentModel().Id
        _library.UpdateSource(id, _source.Text)
        RefreshProfile(id, True)
    End Sub

    Private Sub RequireAvailable(model As HrtfModel)
        If Not _library.VerifyModel(model.Id) Then Throw New InvalidOperationException($"{model.Name} 的文件不可用或内容已改变，请重新导入。")
    End Sub

    Private Sub CheckCurrent()
        Dim model = CurrentModel()
        RequireAvailable(model)
        MessageBox.Show(Me, If(model.Id = HrtfLibrary.BasicId, "内置模型可用。", "文件 SHA256 一致。实际渲染能力将在试听时检查。"), Text)
    End Sub

    Private Sub ApplyDraft()
        Dim model = CurrentModel()
        RequireAvailable(model)
        SelectedModel = model
        DialogResult = DialogResult.OK
    End Sub

    Private Sub RunQuiz(abx As Boolean)
        Dim candidates = CheckedModels()
        If abx Then
            If candidates.Count <> 2 Then Throw New InvalidOperationException("ABX 盲测请勾选任意两个模型。")
        Else
            If Not candidates.Any(Function(m) m.Id = HrtfLibrary.BasicId) Then
                candidates.Insert(0, _library.Models.Single(Function(m) m.Id = HrtfLibrary.BasicId))
            End If
            If candidates.Count < 2 OrElse candidates.Count > 6 Then Throw New InvalidOperationException("自动匹配请勾选 1–5 个 SOFA 模型，将自动加入默认参数模型。")
        End If
        For Each model In candidates
            RequireAvailable(model)
        Next
        Using quiz As New HrtfQuiz(_getPlayer, candidates.ToArray(), abx)
            If quiz.ShowDialog(Me) <> DialogResult.OK Then Return
            Dim report = quiz.Report
            If abx Then
                _library.SaveReport(report)
            Else
                _library.SaveResult(quiz.Recommendation, report)
            End If
            RefreshProfile(keepChecks:=True)
        End Using
    End Sub

    Private Sub ExportProfile()
        Using picker As New SaveFileDialog With {.Filter = "听者档案 (*.json)|*.json", .DefaultExt = "json", .FileName = "HrtfProfile.json",
                                                  .Title = "导出当前听者的报告、来源和本机文件路径（不含 SOFA 文件）"}
            If picker.ShowDialog(Me) = DialogResult.OK Then _library.Export(picker.FileName)
        End Using
    End Sub

    Private NotInheritable Class KeyboardActivatableButton
        Inherits ModernButton

        Friend Sub Activate()
            MyBase.OnClick(EventArgs.Empty)
        End Sub
    End Class

    Private Function KeyboardTarget() As Control
        Dim focused = FindFocusedControl(Me)
        If focused IsNot Nothing Then Return focused
        If TypeOf ActiveControl Is ModernButton OrElse TypeOf ActiveControl Is ModernCheckBox Then Return ActiveControl
        Return Nothing
    End Function

    Private Shared Function FindFocusedControl(parent As Control) As Control
        For Each child As Control In parent.Controls
            If child.Focused Then Return child
            If child.ContainsFocus Then
                Dim nested = FindFocusedControl(child)
                If nested IsNot Nothing Then Return nested
            End If
        Next
        Return Nothing
    End Function

    Private Sub CancelAndClose()
        DialogResult = DialogResult.Cancel
        Close()
    End Sub

    Protected Overrides Function ProcessCmdKey(ByRef msg As Message, keyData As Keys) As Boolean
        Dim keyCode = keyData And Keys.KeyCode
        If keyCode = Keys.Escape Then
            CancelAndClose()
            Return True
        End If

        If keyCode = Keys.Space OrElse keyCode = Keys.Enter Then
            Dim target = KeyboardTarget()
            If target IsNot Nothing AndAlso target.Enabled Then
                Dim button = TryCast(target, KeyboardActivatableButton)
                If button IsNot Nothing Then
                    button.Activate()
                    Return True
                End If

                Dim check = TryCast(target, ModernCheckBox)
                If check IsNot Nothing AndAlso _modelChecks.Contains(check) Then
                    check.Checked = Not check.Checked
                    Dim model = TryCast(check.Tag, HrtfModel)
                    If model IsNot Nothing Then
                        Dim updateDetails = _highlightedModel Is Nothing OrElse _highlightedModel.Id <> model.Id
                        SetHighlightedModel(model, updateDetails)
                    End If
                    Return True
                End If
            End If
        End If

        Return MyBase.ProcessCmdKey(msg, keyData)
    End Function

    Protected Overrides Function ProcessDialogKey(keyData As Keys) As Boolean
        If (keyData And Keys.KeyCode) = Keys.Escape Then
            CancelAndClose()
            Return True
        End If
        Return MyBase.ProcessDialogKey(keyData)
    End Function
End Class
