Option Strict On
Option Infer On

Imports System.Collections.Generic
Imports System.Linq
Imports System.Text

' 仅供播放层读取当前刺激。作答前界面只显示进度，不显示模型或正确方向。
Public NotInheritable Class HrtfTrials
    Public Shared ReadOnly Property Directions As IReadOnlyList(Of String) =
        Array.AsReadOnly({"左前", "右前", "左后", "右后", "左前上", "右前上", "左后上", "右后上"})

    Private Const Baseline As String = "basic"
    Private ReadOnly screening As New Dictionary(Of String, Score)(StringComparer.OrdinalIgnoreCase)
    Private ReadOnly review As New Dictionary(Of String, Score)(StringComparer.OrdinalIgnoreCase)
    Private ReadOnly stimuli As New Queue(Of (Id As String, Direction As Integer))
    Private finalist As String
    Private answered As Integer

    Public Sub New(modelIds As IEnumerable(Of String))
        If modelIds Is Nothing Then Throw New ArgumentNullException(NameOf(modelIds))
        For Each id In modelIds
            If String.IsNullOrWhiteSpace(id) OrElse Not screening.TryAdd(id, New Score()) Then
                Throw New ArgumentException("模型标识不能为空或重复。", NameOf(modelIds))
            End If
        Next
        If screening.Count < 2 OrElse Not screening.ContainsKey(Baseline) Then
            Throw New ArgumentException("需要 basic 和至少一个候选模型。", NameOf(modelIds))
        End If
        Total = (screening.Count + 2) * Directions.Count
        Schedule(screening.Keys.ToArray())
    End Sub

    ' 每个模型各用一次八个方向。按随机循环移位平衡每个模型在组内的出场次序。
    Private Sub Schedule(ids As String())
        Dim orders As New Dictionary(Of String, Integer())
        For Each id In ids
            orders.Add(id, ShuffledDirections())
        Next
        Dim offsets = Enumerable.Range(0, ids.Length).ToArray()
        For block = 0 To Directions.Count - 1
            Dim slot = block Mod ids.Length
            If slot = 0 Then
                Random.Shared.Shuffle(ids)
                Random.Shared.Shuffle(offsets)
            End If
            For i = 0 To ids.Length - 1
                Dim id = ids((i + offsets(slot)) Mod ids.Length)
                stimuli.Enqueue((id, orders(id)(block)))
            Next
        Next
    End Sub

    Friend Shared Function ShuffledDirections() As Integer()
        Dim values = Enumerable.Range(0, Directions.Count).ToArray()
        Random.Shared.Shuffle(values)
        Return values
    End Function

    Public ReadOnly Property Total As Integer
    Public ReadOnly Property Completed As Integer
        Get
            Return answered
        End Get
    End Property
    Public ReadOnly Property IsFinished As Boolean
        Get
            Return answered = Total
        End Get
    End Property
    Public ReadOnly Property IsReview As Boolean
        Get
            Return finalist IsNot Nothing AndAlso Not IsFinished
        End Get
    End Property
    Public ReadOnly Property CurrentModelId As String
        Get
            Return stimuli.Peek().Id
        End Get
    End Property
    Public ReadOnly Property CurrentDirection As Integer
        Get
            Return stimuli.Peek().Direction
        End Get
    End Property

    Public Sub Submit(direction As Integer, externalization As Integer)
        If IsFinished Then Throw New InvalidOperationException("定位测试已结束。")
        If direction < 0 OrElse direction >= Directions.Count Then Throw New ArgumentOutOfRangeException(NameOf(direction))
        If externalization < 1 OrElse externalization > 5 Then Throw New ArgumentOutOfRangeException(NameOf(externalization))
        Dim stage = If(IsReview, review, screening)
        Dim trial = stimuli.Dequeue()
        stage(trial.Id).Record(trial.Direction, direction, externalization)
        answered += 1
        If stimuli.Count = 0 AndAlso Not IsFinished Then
            ' 只让一名候选与基线复核。复核重新随机、单独计分，不用初筛样本填补差距。
            finalist = screening.Keys.Where(Function(id) Not String.Equals(id, Baseline, StringComparison.OrdinalIgnoreCase)).
                OrderByDescending(Function(id) screening(id).Beats(screening(Baseline))).
                ThenByDescending(Function(id) screening(id).Hits).
                ThenBy(Function(id) screening(id).FrontBackErrors + screening(id).HeightErrors).
                ThenByDescending(Function(id) screening(id).Ratings).First()
            review.Add(Baseline, New Score())
            review.Add(finalist, New Score())
            Schedule(review.Keys.ToArray())
        End If
    End Sub

    Public ReadOnly Property RecommendedId As String
        Get
            If Not IsFinished Then Return String.Empty
            If screening(finalist).Beats(screening(Baseline)) AndAlso review(finalist).Beats(review(Baseline)) Then Return finalist
            Return Baseline
        End Get
    End Property

    Public Function Report() As String
        If Not IsFinished Then Return $"定位测试 {Completed}/{Total}，尚未完成。"
        Dim text As New StringBuilder()
        text.AppendLine("初筛")
        For Each item In screening
            text.AppendLine(item.Key & "：" & item.Value.Describe())
        Next
        text.AppendLine("独立复核")
        For Each item In review
            text.AppendLine(item.Key & "：" & item.Value.Describe())
        Next
        text.AppendLine("推荐条件：两阶段均命中至少 5/8，比 basic 多对至少 2 题，前后及高度错误均不增加，外部化均分不降低。")
        text.Append(If(RecommendedId = Baseline, "证据不足，建议保留 basic。", $"建议试用 {RecommendedId}。"))
        Return text.ToString()
    End Function

    Private NotInheritable Class Score
        Public Hits, FrontBackErrors, HeightErrors, Ratings As Integer

        Public Sub Record(expected As Integer, answer As Integer, rating As Integer)
            Dim difference = expected Xor answer
            If difference = 0 Then Hits += 1
            If (difference And 2) <> 0 Then FrontBackErrors += 1
            If (difference And 4) <> 0 Then HeightErrors += 1
            Ratings += rating
        End Sub

        Public Function Beats(reference As Score) As Boolean
            Return Hits >= 5 AndAlso Hits >= reference.Hits + 2 AndAlso
                FrontBackErrors <= reference.FrontBackErrors AndAlso HeightErrors <= reference.HeightErrors AndAlso
                Ratings >= reference.Ratings
        End Function

        Public Function Describe() As String
            Return $"方向命中 {Hits}/8，前后混淆 {FrontBackErrors}/8，高度误判 {HeightErrors}/8，外部化 {Ratings / 8:F2}/5"
        End Function
    End Class
End Class

Public NotInheritable Class HrtfAbx
    Public ReadOnly Property ModelA As String
    Public ReadOnly Property ModelB As String
    Public ReadOnly Property Total As Integer
    Private ReadOnly trials As New Queue(Of (Direction As Integer, IsA As Boolean))
    Private hits As Integer

    Public Sub New(modelA As String, modelB As String, Optional rounds As Integer = 16)
        If String.IsNullOrWhiteSpace(modelA) OrElse String.IsNullOrWhiteSpace(modelB) OrElse
            String.Equals(modelA, modelB, StringComparison.OrdinalIgnoreCase) Then Throw New ArgumentException("ABX 需要两个不同的模型。")
        If rounds < 1 OrElse rounds > 512 Then Throw New ArgumentOutOfRangeException(NameOf(rounds))
        Me.ModelA = modelA
        Me.ModelB = modelB
        Total = rounds
        ' 方向分组平衡，X 必须独立等概率抽取，不能强制 A、B 次数相等后再用二项检验。
        While trials.Count < rounds
            For Each direction In HrtfTrials.ShuffledDirections()
                trials.Enqueue((direction, Random.Shared.Next(2) = 0))
                If trials.Count = rounds Then Exit For
            Next
        End While
    End Sub

    Public ReadOnly Property Completed As Integer
        Get
            Return Total - trials.Count
        End Get
    End Property
    Public ReadOnly Property IsFinished As Boolean
        Get
            Return trials.Count = 0
        End Get
    End Property
    Public ReadOnly Property CurrentDirection As Integer
        Get
            Return trials.Peek().Direction
        End Get
    End Property
    Public ReadOnly Property ModelX As String
        Get
            Return If(trials.Peek().IsA, ModelA, ModelB)
        End Get
    End Property

    Public Sub Submit(chooseA As Boolean)
        If IsFinished Then Throw New InvalidOperationException("ABX 已结束。")
        If trials.Dequeue().IsA = chooseA Then hits += 1
    End Sub

    Public ReadOnly Property Correct As Integer
        Get
            If Not IsFinished Then Throw New InvalidOperationException("固定轮数完成后才公布结果。")
            Return hits
        End Get
    End Property

    Public ReadOnly Property PValue As Double
        Get
            ' P(X >= k) = P(X <= n-k)，从 2^-n 起递推，避免极小上尾的减法损失。
            Dim term = Math.Pow(0.5, Total)
            Dim tail = term
            For i = 1 To Total - Correct
                term = term * (Total - i + 1) / i
                tail += term
            Next
            Return Math.Min(1.0, tail)
        End Get
    End Property

    Public Function Report() As String
        If Not IsFinished Then Return $"ABX {Completed}/{Total}，尚未完成。"
        Dim p = PValue
        Dim result = If(p <= 0.05, "达到显著性，可区分两者。", "未达到显著性，尚无充分证据表明能区分两者。")
        Return $"ABX（A：{ModelA}，B：{ModelB}）答对 {Correct}/{Total}，单侧二项检验 p={p:G5}（α=0.05）。{result}ABX 不判断音质优劣。"
    End Function
End Class
