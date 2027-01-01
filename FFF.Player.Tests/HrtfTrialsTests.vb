Option Strict On
Option Infer On

Imports FFF.Player
Imports System.Collections.Generic

Friend Module HrtfTrialsTests
    Public Function Run() As Integer
        Try
            CheckDirections()
            CheckFallback()
            CheckAbx(0, 1.0)
            CheckAbx(11, 6885 / 65536)
            CheckAbx(12, 2517 / 65536)
            CheckAbx(16, 1 / 65536)
            Console.WriteLine("HRTF 定位和 ABX 测试通过。")
            Return 0
        Catch ex As Exception
            Console.Error.WriteLine(ex.ToString())
            Return 1
        End Try
    End Function

    Private Sub Verify(condition As Boolean, message As String)
        If Not condition Then Throw New InvalidOperationException(message)
    End Sub

    Private Sub Reject(action As Action, expected As Type)
        Try
            action()
        Catch ex As Exception When expected.IsInstanceOfType(ex)
            Return
        End Try
        Throw New Exception("预期拒绝无效操作 " & expected.Name)
    End Sub

    Private Sub CheckDirections()
        Verify(String.Join(",", HrtfTrials.Directions) = "左前,右前,左后,右后,左前上,右前上,左后上,右后上", "方向索引")
        Dim session As New HrtfTrials({"basic", "wrong", "best"})
        Verify(session.Total = 40, "初筛和复核总数")
        Reject(Sub() session.Submit(8, 3), GetType(ArgumentOutOfRangeException))
        Reject(Sub() session.Submit(1, 0), GetType(ArgumentOutOfRangeException))
        Verify(session.Completed = 0, "非法作答不推进")
        Dim seen As New HashSet(Of String)()
        Dim firstCount = 0
        For i = 0 To session.Total - 1
            Verify(session.IsReview = (i >= 24), "复核边界")
            Verify(session.RecommendedId = String.Empty AndAlso Not session.Report().Contains("best"), "提前揭盲")
            Dim id = session.CurrentModelId
            Dim d = session.CurrentDirection
            Verify(d >= 0 AndAlso d < 8 AndAlso seen.Add($"{session.IsReview}/{id}/{d}"), "方向覆盖")
            If session.IsReview Then
                Verify(id <> "wrong", "复核仅保留优胜者与基线")
                If i Mod 2 = 0 AndAlso id = "best" Then firstCount += 1
            End If
            Dim mask = If(id = "best", 0, If(id = "basic", 2, 4))
            session.Submit(d Xor mask, 4)
        Next
        Verify(firstCount = 4, "复核先后平衡")
        Verify(session.IsFinished AndAlso session.RecommendedId = "best", "重复胜出推荐")
        Verify(session.Report().Contains("前后混淆 8/8，高度误判 0/8") AndAlso
               session.Report().Contains("前后混淆 0/8，高度误判 8/8"), "前后及高度分开计分")
        Reject(Sub() session.Submit(0, 3), GetType(InvalidOperationException))
    End Sub

    Private Sub CheckFallback()
        For scenario = 0 To 3
            Dim session As New HrtfTrials({"basic", "candidate"})
            While Not session.IsFinished
                Dim d = session.CurrentDirection
                Dim baseline = session.CurrentModelId = "basic"
                Dim mask = If(baseline, 1, 0)
                Dim rating = 4
                Select Case scenario
                    Case 0 ' 复核打平
                        If session.IsReview Then mask = 0
                    Case 1 ' 外部化下降
                        If Not baseline Then rating = 3
                    Case 2 ' 总命中改善，但新增高度错误
                        If Not baseline AndAlso d = 0 Then mask = 4
                    Case 3 ' 两阶段仅多对一道
                        If baseline AndAlso d <> 0 Then mask = 0
                End Select
                session.Submit(d Xor mask, rating)
            End While
            Verify(session.RecommendedId = "basic", $"保守回退 {scenario}")
        Next
    End Sub

    Private Sub CheckAbx(target As Integer, expected As Double)
        Dim session As New HrtfAbx("basic", "other")
        Dim seen As New HashSet(Of Integer)()
        For i = 0 To 15
            Verify(session.Completed = i AndAlso Not session.Report().Contains("p="), "ABX 进度或提前揭盲")
            If i Mod 8 = 0 Then seen.Clear()
            Verify(seen.Add(session.CurrentDirection), "ABX 方向平衡")
            Dim x = session.ModelX
            Verify(x = session.ModelX AndAlso (x = session.ModelA OrElse x = session.ModelB), "同轮 X 固定")
            session.Submit((x = session.ModelA) = (i < target))
        Next
        Verify(session.IsFinished AndAlso session.Correct = target, "ABX 固定轮数")
        Verify(Math.Abs(session.PValue - expected) < 0.000000000001, "单侧精确二项尾概率")
        Verify(session.Report().Contains("未达到显著性") = (target < 12), "16 轮显著性边界")
        Reject(Sub() session.Submit(True), GetType(InvalidOperationException))
    End Sub
End Module
