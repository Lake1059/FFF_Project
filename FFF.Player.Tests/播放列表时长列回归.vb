Imports System.Collections.Generic
Imports System.IO
Imports System.Drawing
Imports FFF.Player

''' <summary>
''' 播放列表第二列（时长）回归：格式化、两列宽度分配、以及窗体把列表接上后
''' 时长文本回填 + 列宽贴右自增的整链。断言语义见各处注释。
''' </summary>
Friend Module 播放列表时长列回归
    Friend Function 运行() As Integer
        Try
            测时长文本格式()
            测时长列宽()
            测双列分配()
            测播放列表第二列()
            Console.WriteLine("播放列表时长列回归通过。")
            Return 0
        Catch ex As Exception
            Console.Error.WriteLine(ex)
            Return 1
        End Try
    End Function

    Private Sub 测时长文本格式()
        断言(Form播放列表.格式化时长文本(0) = "", "零时长为空")
        断言(Form播放列表.格式化时长文本(-1) = "", "负时长为空")
        断言(Form播放列表.格式化时长文本(TimeSpan.FromSeconds(5).Ticks) = "0:05", "不足 1 小时 m:ss")
        断言(Form播放列表.格式化时长文本(TimeSpan.FromSeconds(59).Ticks) = "0:59", "秒进位边界 m:ss")
        断言(Form播放列表.格式化时长文本(TimeSpan.FromSeconds(60).Ticks) = "1:00", "整分钟")
        断言(Form播放列表.格式化时长文本(TimeSpan.FromSeconds(3599).Ticks) = "59:59", "小时前一刻")
        断言(Form播放列表.格式化时长文本(TimeSpan.FromSeconds(3600).Ticks) = "1:00:00", "整小时 h:mm:ss")
        断言(Form播放列表.格式化时长文本(TimeSpan.FromSeconds(3661).Ticks) = "1:01:01", "带秒进位 h:mm:ss")
        断言(Form播放列表.格式化时长文本(New TimeSpan(12, 34, 56).Ticks) = "12:34:56", "多小时")
    End Sub

    Private Sub 测时长列宽()
        ' 96 DPI：文本 60 + 内边距 15 + 富余 12 = 87
        断言(Form播放列表.计算时长列宽(60, 15, 96) = 87, "96 DPI 时长列宽=文本+内边距+富余")
        断言(Form播放列表.计算时长列宽(0, 15, 96) = 27, "无文本也保留内边距与富余（列在但空）")
        ' 144 DPI(1.5x)：文本宽是像素值不再缩放，内边距 15×1.5=22.5 与富余 12×1.5=18 取 CInt(半分靠偶数)→22
        断言(Form播放列表.计算时长列宽(60, 15, 144) = 100, "144 DPI 同步缩放")
        ' 防御性参数
        Try
            Form播放列表.计算时长列宽(10, 15, 0)
            断言(False, "DPI<=0 必须抛")
        Catch ex As ArgumentOutOfRangeException
        End Try
        Try
            Form播放列表.计算时长列宽(10, -1, 96)
            断言(False, "负内边距必须抛")
        Catch ex As ArgumentOutOfRangeException
        End Try
    End Sub

    Private Sub 测双列分配()
        Dim 常规 = Form播放列表.计算双列列宽(400, 87)
        断言(常规.文件名列宽 = 313 AndAlso 常规.时长列 = 87, "总宽 400 时长列 87 靠右")
        Dim 压缩 = Form播放列表.计算双列列宽(80, 70)
        断言(压缩.文件名列宽 = 40 AndAlso 压缩.时长列 = 40, "时长列压到半宽保文件名")
        Dim 超宽 = Form播放列表.计算双列列宽(50, 600)
        断言(超宽.文件名列宽 = 25 AndAlso 超宽.时长列 = 25, "时长文本超宽截到半宽")
        Dim 极窄 = Form播放列表.计算双列列宽(1, 1)
        断言(极窄.文件名列宽 = 1 AndAlso 极窄.时长列 = 1, "总宽 1 两列各 1")
        Try
            Form播放列表.计算双列列宽(0, 10)
            断言(False, "总宽<=0 必须抛")
        Catch ex As ArgumentOutOfRangeException
        End Try
    End Sub

    Private Sub 测播放列表第二列()
        Dim 临时 = 建临时目录()
        Try
            Dim 文件A = Path.Combine(临时.FullName, "a.mkv")
            Dim 文件B = Path.Combine(临时.FullName, "b.mkv")
            File.WriteAllText(文件A, "fixture")
            File.WriteAllText(文件B, "fixture")

            Using 窗口 As New Form播放列表()
                断言(窗口.UltraDetailListView1.Columns.Count >= 2, "设计器带第二列")
                断言(窗口.UltraDetailListView1.Columns(1).Text = "时长", "第二列标题是时长")
                断言(窗口.UltraDetailListView1.Columns(1).WordWrapHeightFixed, "时长列固定行高单行省略")
                ' 窗体未创建句柄：DPI 落到默认 96、DeviceDpi 稳定；给固定客户区让宽度可预期。
                窗口.UltraDetailListView1.ClientSize = New Size(400, 300)

                Dim 数据 As New 播放列表()
                数据.添加多个({文件A, 文件B})
                窗口.连接(数据, Sub(索引 As Integer) If 索引 >= 0 Then Return,
                          Function() "")
                断言(窗口.UltraDetailListView1.Items.Count = 2, "连接后两行")
                断言(窗口.UltraDetailListView1.Items(0).SubItems(0).Text = "a.mkv", "第一行文件名")
                断言(窗口.UltraDetailListView1.Items(0).SubItems(1).Text = "", "未探知时时长为空")

                ' 单列可用总宽（控件 Padding=10、BorderSize=0、BorderRadius=10、96DPI）
                Dim 期望总宽 = Form播放列表.计算列表列宽(400, 20, 0, 10, 96)
                断言(窗口.UltraDetailListView1.Columns(0).Width + 窗口.UltraDetailListView1.Columns(1).Width =
                     期望总宽, "两列合计等于可用总宽")
                Dim 期望空列 = Form播放列表.计算双列列宽(期望总宽, Form播放列表.计算时长列宽(0, 15, 96))
                断言(窗口.UltraDetailListView1.Columns(1).Width = 期望空列.时长列, "无时长文本时列宽=内边距+富余")

                ' 回填已知时长（与 应用时长批次 同一投入点）
                窗口.应用时长批次({New KeyValuePair(Of String, String)(文件A, "1:23"),
                                   New KeyValuePair(Of String, String)(文件B, "59:59")})
                断言(窗口.UltraDetailListView1.Items(0).SubItems(1).Text = "1:23", "第一行回填时长")
                断言(窗口.UltraDetailListView1.Items(1).SubItems(1).Text = "59:59", "第二行回填时长")

                ' 列宽改按最长时长文本扩大，但仍合计总宽、文件名列不越界
                Dim 最长 = Math.Max(
                    LakeUI.D3D_TextInterop.MeasureWidth("1:23", 窗口.UltraDetailListView1.Font, 1.0F),
                    LakeUI.D3D_TextInterop.MeasureWidth("59:59", 窗口.UltraDetailListView1.Font, 1.0F))
                Dim 期望回填列 = Form播放列表.计算双列列宽(期望总宽, Form播放列表.计算时长列宽(最长, 15, 96))
                断言(窗口.UltraDetailListView1.Columns(1).Width = 期望回填列.时长列, "列宽按最长时长文本扩大")
                断言(窗口.UltraDetailListView1.Columns(0).Width = 期望回填列.文件名列宽, "文件名列吃到剩余宽度")
                断言(窗口.UltraDetailListView1.Columns(0).Width + 窗口.UltraDetailListView1.Columns(1).Width =
                     期望总宽, "扩列后两列仍合计总宽")
            End Using
        Finally
            临时.Delete(recursive:=True)
        End Try
    End Sub

    ''' <summary>
    ''' 个别环境对未签名进程拒绝在系统 Temp 下建目录（既有套件的
    ''' CreateTempSubdirectory 同样报 UnauthorizedAccess，与本特征无关），
    ''' 退化到测试输出目录旁的 scratch，路径永远可写、清理可预期。
    ''' </summary>
    Private Function 建临时目录() As DirectoryInfo
        Try
            Return Directory.CreateTempSubdirectory("fff-playlist-duration-")
        Catch ex As UnauthorizedAccessException
            Dim 根 = Path.Combine(AppContext.BaseDirectory, "_playlist-duration-scratch")
            Directory.CreateDirectory(根)
            Return Directory.CreateDirectory(Path.Combine(根, Guid.NewGuid().ToString("N")))
        End Try
    End Function

    Private Sub 断言(条件 As Boolean, 名称 As String)
        If Not 条件 Then Throw New InvalidOperationException("FAIL  " & 名称)
        Console.WriteLine("ok    " & 名称)
    End Sub
End Module