Option Strict On
Option Infer On

Imports System.Drawing
Imports System.Linq
Imports System.Windows.Forms

Friend NotInheritable Class HrtfProfiles
    Inherits Form

    Private Shared ReadOnly Surface As Color = Color.FromArgb(25, 32, 43)
    Private Shared ReadOnly Accent As Color = Color.FromArgb(96, 219, 206)
    Private ReadOnly _getPlayer As Func(Of IntPtr)
    Private ReadOnly _library As New HrtfLibrary()
    Private ReadOnly _listeners As New ComboBox With {.DropDownStyle = ComboBoxStyle.DropDownList, .Width = 165, .FlatStyle = FlatStyle.Flat, .AccessibleName = "当前听者"}
    Private ReadOnly _name As New TextBox With {.Width = 150, .PlaceholderText = "听者名称", .AccessibleName = "听者名称"}
    Private ReadOnly _models As New CheckedListBox With {.Dock = DockStyle.Fill, .CheckOnClick = True, .IntegralHeight = False, .HorizontalScrollbar = True, .AccessibleName = "测试模型"}
    Private ReadOnly _source As New TextBox With {.Width = 270, .PlaceholderText = "来源、授权或备注", .AccessibleName = "来源备注"}
    Private ReadOnly _details As New TextBox With {.Dock = DockStyle.Fill, .Multiline = True, .ReadOnly = True, .ScrollBars = ScrollBars.Vertical, .AccessibleName = "模型路径和指纹"}
    Private ReadOnly _report As New TextBox With {.Dock = DockStyle.Fill, .Multiline = True, .ReadOnly = True, .ScrollBars = ScrollBars.Vertical, .AccessibleName = "测试报告"}
    Private ReadOnly _recommendation As New Label With {.Dock = DockStyle.Fill, .AutoEllipsis = True, .TextAlign = ContentAlignment.MiddleLeft, .ForeColor = Accent}
    Private ReadOnly _saveSource As Button
    Private ReadOnly _remove As Button
    <System.ComponentModel.DesignerSerializationVisibility(System.ComponentModel.DesignerSerializationVisibility.Hidden)>
    Friend Property SelectedModel As HrtfModel

    Friend Sub New(getPlayer As Func(Of IntPtr))
        _getPlayer = getPlayer
        Text = "声航  ·  听者与 HRTF 模型"
        StartPosition = FormStartPosition.CenterParent
        ShowInTaskbar = False
        AutoScaleMode = AutoScaleMode.Dpi
        BackColor = Color.FromArgb(10, 13, 18)
        ForeColor = Color.WhiteSmoke
        Font = New Font("Microsoft YaHei UI", 9.5F)
        ClientSize = New Size(900, 640)
        MinimumSize = New Size(810, 550)
        For Each field As Control In New Control() {_listeners, _name, _models, _source, _details, _report}
            field.BackColor = Surface
            field.ForeColor = ForeColor
        Next

        Dim grid As New TableLayoutPanel With {.Dock = DockStyle.Fill, .ColumnCount = 1, .Padding = New Padding(14), .RowCount = 9}
        grid.ColumnStyles.Add(New ColumnStyle(SizeType.Percent, 100))
        For Each rowHeight As Integer In New Integer() {0, 0, 42, 0, 0, 0, 0, 58, 0}
            grid.RowStyles.Add(New RowStyle(If(rowHeight = 0, SizeType.AutoSize, SizeType.Percent), rowHeight))
        Next
        _saveSource = CommandButton("保存备注", AddressOf SaveSource)
        _remove = CommandButton("移除模型", AddressOf RemoveCurrent)
        Dim dismiss = CommandButton("关闭", Sub() DialogResult = DialogResult.Cancel)
        CancelButton = dismiss
        grid.Controls.Add(Bar(Hint("听者"), _listeners, _name, CommandButton("新增", AddressOf AddProfile),
                              CommandButton("改名", AddressOf RenameProfile), CommandButton("删除听者", AddressOf DeleteProfile)), 0, 0)
        grid.Controls.Add(Bar(Hint("勾选参加测试的模型。自动匹配含默认模型共 2–6 个，ABX 任选两个。")), 0, 1)
        grid.Controls.Add(_models, 0, 2)
        grid.Controls.Add(Bar(CommandButton("导入 SOFA", AddressOf ImportModel), _remove, _source, _saveSource,
                              CommandButton("重新校验", AddressOf CheckCurrent)), 0, 3)
        _details.MinimumSize = New Size(0, 58)
        grid.Controls.Add(_details, 0, 4)
        grid.Controls.Add(Bar(CommandButton("自动匹配", Sub() RunQuiz(False), True), CommandButton("ABX 盲测", Sub() RunQuiz(True)),
                              Hint("自动匹配写入推荐；ABX 报告单独保存，不覆盖定位报告。")), 0, 5)
        _recommendation.MinimumSize = New Size(0, 28)
        grid.Controls.Add(_recommendation, 0, 6)
        grid.Controls.Add(_report, 0, 7)
        grid.Controls.Add(Bar(CommandButton("将高亮模型写入草稿", AddressOf ApplyDraft, True),
                              CommandButton("导出当前档案", AddressOf ExportProfile), dismiss), 0, 8)
        Controls.Add(grid)
        AddHandler _listeners.SelectionChangeCommitted, Sub() PerformAction(AddressOf ChangeProfile)
        AddHandler _models.SelectedIndexChanged, Sub() ShowDetails()
        RefreshProfile()
    End Sub

    Private Shared Function Bar(ParamArray items As Control()) As FlowLayoutPanel
        Dim row As New FlowLayoutPanel With {.Dock = DockStyle.Fill, .AutoSize = True, .Margin = System.Windows.Forms.Padding.Empty}
        row.Controls.AddRange(items)
        Return row
    End Function

    Private Shared Function Hint(caption As String) As Label
        Return New Label With {.AutoSize = True, .Text = caption, .Margin = New Padding(4, 8, 6, 8), .ForeColor = Color.LightSteelBlue}
    End Function

    Private Function CommandButton(caption As String, action As Action, Optional primary As Boolean = False) As Button
        Dim button As New Button With {.Text = caption, .AutoSize = True, .FlatStyle = FlatStyle.Flat,
            .Padding = New Padding(6, 2, 6, 2), .BackColor = If(primary, Accent, Surface), .ForeColor = If(primary, BackColor, ForeColor)}
        button.FlatAppearance.BorderSize = 0
        AddHandler button.Click, Sub() PerformAction(action)
        Return button
    End Function

    Private Sub PerformAction(action As Action)
        Try
            action()
        Catch ex As Exception
            MessageBox.Show(Me, ex.Message, Text, MessageBoxButtons.OK, MessageBoxIcon.Warning)
        End Try
    End Sub

    Private Sub RefreshProfile(Optional highlight As String = Nothing, Optional keepChecks As Boolean = False)
        Dim profile = _library.Current
        Dim checkedIds = _models.CheckedItems.Cast(Of HrtfModel)().Select(Function(m) m.Id).ToHashSet()
        _listeners.Items.Clear()
        For Each listener In _library.Listeners
            Dim index = _listeners.Items.Add(listener)
            If listener.Id = profile.Id Then _listeners.SelectedIndex = index
        Next
        _name.Text = profile.Name
        _models.Items.Clear()
        For Each model In profile.Models
            Dim index = _models.Items.Add(model, If(keepChecks, checkedIds.Contains(model.Id), model.Id = HrtfLibrary.BasicId))
            If model.Id = If(highlight, profile.RecommendedModelId) Then _models.SelectedIndex = index
            If model.Id = profile.RecommendedModelId Then _recommendation.Text = "当前推荐    " & model.Name & "    ·    测试报告"
        Next
        _report.Text = 报告文本(profile)
        ShowDetails()
    End Sub

    ' 定位报告与 ABX 复测报告分开保存，界面按出现顺序合并展示。
    Friend Shared Function 报告文本(profile As HrtfListener) As String
        Dim sections As New List(Of String)()
        If Not String.IsNullOrWhiteSpace(profile.Report) Then sections.Add(profile.Report)
        If Not String.IsNullOrWhiteSpace(profile.AbxReport) Then sections.Add(profile.AbxReport)
        Return If(sections.Count = 0, "尚未完成测试。", String.Join(Environment.NewLine & Environment.NewLine, sections))
    End Function

    Private Sub ChangeProfile()
        Dim listener = DirectCast(_listeners.SelectedItem, HrtfListener)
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
        Dim model = TryCast(_models.SelectedItem, HrtfModel)
        If model Is Nothing Then Throw New InvalidOperationException("请先选择一个模型。")
        Return model
    End Function

    Private Sub ShowDetails()
        If _models.SelectedIndex < 0 Then Return
        Dim model = CurrentModel()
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
            _models.SetItemChecked(_models.SelectedIndex, True)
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
        Dim candidates = _models.CheckedItems.Cast(Of HrtfModel)().ToList()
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
End Class
