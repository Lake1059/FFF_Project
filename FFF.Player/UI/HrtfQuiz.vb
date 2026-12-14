Option Strict On
Option Infer On

Imports System.Drawing
Imports System.Linq
Imports System.Text.RegularExpressions
Imports System.Windows.Forms

Friend NotInheritable Class HrtfQuiz
    Inherits Form

    Private ReadOnly sources As HrtfModel()
    Private ReadOnly playback As HrtfPlayback
    Private ReadOnly locationTest As HrtfTrials
    Private ReadOnly comparison As HrtfAbx
    Private ReadOnly progressLabel As New Label()
    Private ReadOnly statusLabel As New Label()
    Private ReadOnly listenButtons As Button()
    Private ReadOnly heard As Boolean()
    Private ReadOnly answers As RadioButton()
    Private ReadOnly ratings As RadioButton()
    Private ReadOnly submitButton As Button = MakeButton("提交答案")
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
        ClientSize = New Size(590, If(abx, 330, 470))
        BackColor = Color.FromArgb(26, 29, 35)
        ForeColor = Color.WhiteSmoke
        Font = New Font("Microsoft YaHei UI", 10.0F)
        Dim layout As New TableLayoutPanel With {.Dock = DockStyle.Fill, .ColumnCount = 1, .Padding = New Padding(20, 12, 20, 12)}
        Controls.Add(layout)
        AddCaption(layout, progressLabel, "", Color.FromArgb(116, 211, 255))
        AddCaption(layout, New Label(), If(abx, "请分别试听 A、B 和 X，再判断 X 与哪一个相同。", "请戴好耳机，试听后选择听到的方向，并为声音的外部化程度评分。"), ForeColor)

        Dim titles = If(abx, New String() {"试听 A", "试听 B", "试听 X"}, New String() {"试听当前声音"})
        listenButtons = titles.Select(Function(title) MakeButton(title)).ToArray()
        heard = New Boolean(titles.Length - 1) {}
        Dim listens = MakeGrid(titles.Length, 1)
        For Each button In listenButtons
            AddHandler button.Click, AddressOf Listen
            listens.Controls.Add(button)
        Next
        layout.Controls.Add(listens)
        AddCaption(layout, statusLabel, "正在准备试听声音…", Color.LightSteelBlue)
        answers = AddChoices(layout, If(abx, New String() {"X 与 A 相同", "X 与 B 相同"}, HrtfTrials.Directions.ToArray()), If(abx, 2, 4))
        If Not abx Then
            AddCaption(layout, New Label(), "外部化评分　1 = 声音在头内，5 = 声音清晰地来自头外", ForeColor)
            ratings = AddChoices(layout, {"1", "2", "3", "4", "5"}, 5)
        Else
            ratings = Array.Empty(Of RadioButton)()
        End If
        Dim actions = MakeGrid(2, 1)
        Dim quit = MakeButton("退出测试")
        quit.DialogResult = DialogResult.Cancel
        CancelButton = quit
        actions.Controls.Add(quit)
        submitButton.BackColor = Color.FromArgb(25, 102, 146)
        AddHandler submitButton.Click, AddressOf SubmitAnswer
        actions.Controls.Add(submitButton)
        layout.Controls.Add(actions)
        playback = New HrtfPlayback(getPlayer)
        BeginRound()
    End Sub

    Private Shared Sub AddCaption(layout As TableLayoutPanel, caption As Label, value As String, ink As Color)
        caption.Text = value
        caption.ForeColor = ink
        caption.Dock = DockStyle.Top
        caption.Height = 36
        caption.TextAlign = ContentAlignment.MiddleLeft
        layout.Controls.Add(caption)
    End Sub

    Private Shared Function MakeGrid(columns As Integer, rows As Integer) As TableLayoutPanel
        Dim grid As New TableLayoutPanel With {.Dock = DockStyle.Top, .Height = rows * 48, .ColumnCount = columns, .RowCount = rows, .Margin = Padding.Empty}
        For i = 1 To columns
            grid.ColumnStyles.Add(New ColumnStyle(SizeType.Percent, 100.0F / columns))
        Next
        For i = 1 To rows
            grid.RowStyles.Add(New RowStyle(SizeType.Percent, 100.0F / rows))
        Next
        Return grid
    End Function

    Private Shared Function MakeButton(title As String) As Button
        Return New Button With {.Text = title, .Dock = DockStyle.Fill, .FlatStyle = FlatStyle.Flat,
            .BackColor = Color.FromArgb(49, 57, 70), .ForeColor = Color.WhiteSmoke}
    End Function

    Private Function AddChoices(layout As TableLayoutPanel, titles As String(), columns As Integer) As RadioButton()
        Dim grid = MakeGrid(columns, titles.Length \ columns)
        Dim choices(titles.Length - 1) As RadioButton
        For i = 0 To titles.Length - 1
            Dim choice As New RadioButton With {.Appearance = Appearance.Button, .Dock = DockStyle.Fill,
                .FlatStyle = FlatStyle.Flat, .Text = titles(i), .TextAlign = ContentAlignment.MiddleCenter,
                .BackColor = Color.FromArgb(42, 48, 58), .ForeColor = Color.WhiteSmoke}
            choice.FlatAppearance.CheckedBackColor = Color.FromArgb(25, 102, 146)
            AddHandler choice.CheckedChanged, Sub() UpdateButtons()
            choices(i) = choice
            grid.Controls.Add(choice)
        Next
        layout.Controls.Add(grid)
        Return choices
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
            listenButtons(i).BackColor = If(heard(i), Color.FromArgb(24, 105, 90), Color.FromArgb(49, 57, 70))
        Next
        For Each choice In answers.Concat(ratings)
            choice.Enabled = ready
        Next
        submitButton.Enabled = ready AndAlso answers.Any(Function(a) a.Checked) AndAlso
            (comparison IsNot Nothing OrElse ratings.Any(Function(r) r.Checked))
    End Sub

    Private Async Sub Listen(sender As Object, e As EventArgs)
        If busy OrElse released Then Return
        Dim index = Array.IndexOf(listenButtons, DirectCast(sender, Button))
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

    Protected Overrides Sub Dispose(disposing As Boolean)
        If disposing Then ReleasePlayback()
        MyBase.Dispose(disposing)
    End Sub
End Class
