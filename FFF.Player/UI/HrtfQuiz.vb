Option Strict On
Option Infer On

Imports System.Drawing
Imports System.Linq
Imports System.Text.RegularExpressions
Imports System.Windows.Forms
Imports LakeUI

Friend NotInheritable Class HrtfQuiz
    Inherits Form

    Private Shared ReadOnly Background As Color = Color.FromArgb(24, 24, 24)
    Private Shared ReadOnly Surface As Color = Color.FromArgb(32, 32, 32)
    Private Shared ReadOnly Ink As Color = Color.FromArgb(220, 220, 220)
    Private Shared ReadOnly Muted As Color = Color.FromArgb(160, 160, 160)
    Private Shared ReadOnly Accent As Color = Color.OliveDrab
    Private Shared ReadOnly AccentBright As Color = Color.YellowGreen
    Private Shared ReadOnly HoverSurface As Color = Color.FromArgb(40, 220, 220, 220)
    Private Shared ReadOnly PressedSurface As Color = Color.FromArgb(80, 220, 220, 220)

    Private ReadOnly sources As HrtfModel()
    Private ReadOnly playback As HrtfPlayback
    Private ReadOnly locationTest As HrtfTrials
    Private ReadOnly comparison As HrtfAbx
    Private ReadOnly progressLabel As New Label()
    Private ReadOnly statusLabel As New Label()
    Private ReadOnly listenButtons As ModernButton()
    Private ReadOnly heard As Boolean()
    Private ReadOnly answers As ModernCheckBox()
    Private ReadOnly ratings As ModernCheckBox()
    Private ReadOnly submitButton As ModernButton = MakeButton("提交答案", primary:=True)
    Private busy As Boolean = True
    Private released As Boolean
    Private resultText As String = ""
    Private resultId As String = ""

    Public ReadOnly Property Report As String
        Get
            Return resultText
        End Get
    End Property

    Public ReadOnly Property Recommendation As String
        Get
            Return resultId
        End Get
    End Property

    Public Sub New(getPlayer As Func(Of IntPtr), models As HrtfModel(), abx As Boolean)
        sources = models.ToArray()
        If abx Then
            If sources.Length <> 2 Then Throw New ArgumentException("ABX 需要两个模型。", NameOf(models))
            Random.Shared.Shuffle(sources)
            comparison = New HrtfAbx(sources(0).Id, sources(1).Id)
        Else
            locationTest = New HrtfTrials(sources.Select(Function(m) m.Id))
        End If

        Text = If(abx, "ABX 辨别测试", "耳机空间定位测试")
        StartPosition = FormStartPosition.CenterParent
        FormBorderStyle = FormBorderStyle.FixedDialog
        MinimizeBox = False
        MaximizeBox = False
        ShowInTaskbar = False
        AutoScaleMode = AutoScaleMode.Dpi
        AutoScaleDimensions = New SizeF(96, 96)
        ClientSize = New Size(660, If(abx, 360, 500))
        MinimumSize = ClientSize
        BackColor = Background
        ForeColor = Ink
        Font = New Font("Microsoft YaHei UI", 10.0F)

        Dim layout As New TableLayoutPanel With {
            .Dock = DockStyle.Fill, .ColumnCount = 1, .Padding = New Padding(22, 14, 22, 14),
            .BackColor = Background}
        Controls.Add(layout)
        AddCaption(layout, progressLabel, "", Accent)
        AddCaption(layout, New Label(),
                   If(abx, "请分别试听 A、B 和 X，再判断 X 与哪一个相同。",
                      "请戴好耳机，试听后选择听到的方向，并为声音的外部化程度评分。"), Ink)

        Dim titles = If(abx, New String() {"试听 A", "试听 B", "试听 X"}, New String() {"试听当前声音"})
        listenButtons = titles.Select(Function(title) MakeButton(title)).ToArray()
        heard = New Boolean(titles.Length - 1) {}
        Dim listens = MakeGrid(titles.Length, 1)
        For Each button In listenButtons
            AddHandler button.Click, AddressOf Listen
            listens.Controls.Add(button)
        Next
        layout.Controls.Add(listens)
        AddCaption(layout, statusLabel, "正在准备试听声音…", Muted)

        answers = AddChoices(layout,
                             If(abx, New String() {"X 与 A 相同", "X 与 B 相同"}, HrtfTrials.Directions.ToArray()),
                             If(abx, 2, 4))
        If Not abx Then
            AddCaption(layout, New Label(), "外部化评分　1 = 声音在头内，5 = 声音清晰地来自头外", Muted)
            ratings = AddChoices(layout, {"1", "2", "3", "4", "5"}, 5)
        Else
            ratings = Array.Empty(Of ModernCheckBox)()
        End If

        Dim actions = MakeGrid(2, 1)
        Dim quit = MakeButton("退出测试")
        AddHandler quit.Click, Sub() DialogResult = DialogResult.Cancel
        actions.Controls.Add(quit)
        AddHandler submitButton.Click, AddressOf SubmitAnswer
        actions.Controls.Add(submitButton)
        layout.Controls.Add(actions)

        playback = New HrtfPlayback(getPlayer)
        Dim tabIndex = 0
        AssignTabOrder(Me, tabIndex)
        BeginRound()
    End Sub

    Private Shared Sub AddCaption(layout As TableLayoutPanel, caption As Label, value As String, ink As Color)
        caption.Text = value
        caption.ForeColor = ink
        caption.BackColor = Color.Transparent
        caption.Dock = DockStyle.Top
        caption.Height = 34
        caption.Margin = New Padding(0, 2, 0, 2)
        caption.TextAlign = ContentAlignment.MiddleLeft
        layout.Controls.Add(caption)
    End Sub

    Private Shared Function MakeGrid(columns As Integer, rows As Integer) As TableLayoutPanel
        Dim grid As New TableLayoutPanel With {
            .Dock = DockStyle.Top, .Height = rows * 46 + 8, .ColumnCount = columns,
            .RowCount = rows, .Margin = Padding.Empty, .Padding = New Padding(0, 4, 0, 4),
            .BackColor = Color.Transparent}
        For i = 1 To columns
            grid.ColumnStyles.Add(New ColumnStyle(SizeType.Percent, 100.0F / columns))
        Next
        For i = 1 To rows
            grid.RowStyles.Add(New RowStyle(SizeType.Percent, 100.0F / rows))
        Next
        Return grid
    End Function

    Private Shared Function MakeButton(title As String, Optional primary As Boolean = False) As ModernButton
        Return New KeyboardActivatableButton With {
            .AutoSize = False, .BackColor = Color.Transparent,
            .BackColor1 = If(primary, Accent, Surface), .BorderColor = Color.Transparent,
            .BorderRadius = 5, .BorderSize = 0, .Dock = DockStyle.Fill,
            .ForeColor = If(primary, Color.White, Ink), .HoverBackColor1 = If(primary, AccentBright, HoverSurface),
            .PressedBackColor1 = If(primary, Accent, PressedSurface), .Margin = New Padding(3),
            .Text = title, .TabStop = True}
    End Function

    Private Function AddChoices(layout As TableLayoutPanel, titles As String(), columns As Integer) As ModernCheckBox()
        Dim grid = MakeGrid(columns, titles.Length \ columns)
        Dim choices(titles.Length - 1) As ModernCheckBox
        For i = 0 To titles.Length - 1
            Dim choice As New ModernCheckBox With {
                .AutoSize = False, .BackColor = Surface, .BoxBorderRadius = 5,
                .BoxBorderSize = 0, .BoxCheckedBackColor = Accent, .BoxInnerPadding = 6,
                .BoxSize = 22, .BoxTextSpacing = 10, .BoxUncheckedBackColor = Surface,
                .CheckMode = ModernCheckBox.CheckModeEnum.RadioButton, .ClickAnywhere = True,
                .Dock = DockStyle.Fill, .ForeColor = Ink, .Margin = New Padding(3),
                .Padding = New Padding(10, 0, 10, 0), .Text = titles(i), .TabStop = True}
            choice.HoverCheckedBackColor = AccentBright
            choice.HoverUncheckedBackColor = HoverSurface
            AddHandler choice.CheckedChanged, Sub() UpdateButtons()
            choices(i) = choice
            grid.Controls.Add(choice)
        Next
        layout.Controls.Add(grid)
        Return choices
    End Function

    Private Shared Sub AssignTabOrder(parent As Control, ByRef index As Integer)
        For Each child As Control In parent.Controls
            If TypeOf child Is ModernButton OrElse TypeOf child Is ModernCheckBox Then
                child.TabIndex = index
                index += 1
            End If
            If child.HasChildren Then AssignTabOrder(child, index)
        Next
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

    Private Async Sub Prepare(sender As Object, e As EventArgs) Handles Me.Shown
        Try
            Await playback.PrepareAsync(sources)
            If released Then Return
            busy = False
            statusLabel.Text = "准备就绪，请从较低音量开始试听。"
            UpdateButtons()
        Catch ex As Exception
            If released Then Return
            MessageBox.Show(Me, ex.Message, "无法准备试听声音", MessageBoxButtons.OK, MessageBoxIcon.Error)
            DialogResult = DialogResult.Cancel
        End Try
    End Sub

    Private Sub BeginRound()
        Dim index = If(comparison Is Nothing, locationTest.Completed, comparison.Completed)
        Dim count = If(comparison Is Nothing, locationTest.Total, comparison.Total)
        Dim stage = If(comparison IsNot Nothing, "ABX", If(locationTest.IsReview, "独立复核", "定位初筛"))
        progressLabel.Text = $"{stage}     第 {index + 1} / {count} 题"
        Array.Clear(heard)
        For Each choice In answers.Concat(ratings)
            choice.Checked = False
        Next
        If Not busy Then statusLabel.Text = "请试听本题声音。"
        UpdateButtons()
    End Sub

    Private Sub UpdateButtons()
        Dim ready = Not busy AndAlso heard.All(Function(done) done)
        For i = 0 To listenButtons.Length - 1
            listenButtons(i).Enabled = Not busy
            listenButtons(i).BackColor1 = If(heard(i), Accent, Surface)
            listenButtons(i).HoverBackColor1 = If(heard(i), AccentBright, HoverSurface)
            listenButtons(i).PressedBackColor1 = If(heard(i), Accent, PressedSurface)
        Next
        For Each choice In answers.Concat(ratings)
            choice.Enabled = ready
        Next
        submitButton.Enabled = ready AndAlso answers.Any(Function(a) a.Checked) AndAlso
            (comparison IsNot Nothing OrElse ratings.Any(Function(r) r.Checked))
    End Sub

    Private Async Sub Listen(sender As Object, e As EventArgs)
        If busy OrElse released Then Return
        Dim index = Array.IndexOf(listenButtons, DirectCast(sender, ModernButton))
        busy = True
        heard(index) = False
        UpdateButtons()
        statusLabel.Text = "正在播放…"
        Try
            If comparison Is Nothing Then
                Await playback.PlayAsync(locationTest.CurrentModelId, locationTest.CurrentDirection)
            Else
                Dim id = If(index = 0, comparison.ModelA, If(index = 1, comparison.ModelB, comparison.ModelX))
                Await playback.PlayAsync(id, comparison.CurrentDirection)
            End If
            If released Then Return
            heard(index) = True
            statusLabel.Text = If(heard.All(Function(done) done), "可以作答，也可重复试听。", "请继续试听剩余的声音。")
        Catch ex As Exception
            If released Then Return
            statusLabel.Text = "播放失败，请重新试听。"
            MessageBox.Show(Me, ex.Message, "试听失败", MessageBoxButtons.OK, MessageBoxIcon.Warning)
        Finally
            busy = False
            If Not released Then UpdateButtons()
        End Try
    End Sub

    Private Sub SubmitAnswer(sender As Object, e As EventArgs)
        If released OrElse Not submitButton.Enabled Then Return
        Dim answer = Array.FindIndex(answers, Function(a) a.Checked)
        If comparison Is Nothing Then
            locationTest.Submit(answer, Array.FindIndex(ratings, Function(r) r.Checked) + 1)
            If locationTest.IsFinished Then
                resultText = locationTest.Report()
                resultId = locationTest.RecommendedId
            End If
        Else
            comparison.Submit(answer = 0)
            If comparison.IsFinished Then resultText = comparison.Report()
        End If
        If resultText.Length = 0 Then
            BeginRound()
            Return
        End If
        ' 一次替换，避免文件名中包含 basic 时被二次改写。
        Dim names = sources.ToDictionary(Function(m) m.Id, Function(m) m.Name)
        Dim pattern = String.Join("|", names.Keys.Select(Function(id) Regex.Escape(id)))
        resultText = Regex.Replace(resultText, pattern, Function(match) names(match.Value))
        DialogResult = DialogResult.OK
    End Sub

    Private Sub ReleasePlayback()
        If released Then Return
        released = True
        playback?.Dispose()
    End Sub

    Protected Overrides Sub OnFormClosed(e As FormClosedEventArgs)
        ReleasePlayback()
        MyBase.OnFormClosed(e)
    End Sub

    Private Sub CancelAndClose()
        ReleasePlayback()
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

                Dim choice = TryCast(target, ModernCheckBox)
                If choice IsNot Nothing AndAlso answers.Concat(ratings).Contains(choice) Then
                    choice.Checked = True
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

    Protected Overrides Sub Dispose(disposing As Boolean)
        If disposing Then ReleasePlayback()
        MyBase.Dispose(disposing)
    End Sub
End Class
