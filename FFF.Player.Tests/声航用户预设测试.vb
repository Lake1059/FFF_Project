Imports FFF.Player
Imports System.IO

''' <summary>用户预设的无界面回归：验证原子写入、严格读取、覆盖、删除和非法输入拒绝。</summary>
Friend Module 声航用户预设测试
    Friend Function 运行() As Integer
        ' 在测试输出目录建立临时沙盒；某些 CI 运行器会禁止进程写入系统 TEMP。
        Dim 根目录 = Path.Combine(AppContext.BaseDirectory, ".preset-test-" & Guid.NewGuid().ToString("N"))
        Dim 失败 As Integer = 0
        Try
            Dim 存储 As New 声航用户预设存储(根目录)
            Dim 原配置 As New 声航渲染配置 With {
                .主增益Db = -3.5F,
                .声床策略 = 声航声床策略.自动,
                .HOA最大阶数 = 2UI,
                .对象宽度缩放 = 1.2F,
                .对象扩散缩放 = 0.8F,
                .头宽缩放 = 1.05F,
                .耳高 = -0.15F,
                .双耳时差缩放 = 0.9F,
                .亮度Db = 1.5F,
                .交叉馈送 = 0.08F,
                .低音管理 = True,
                .低音分频Hz = 80.0F,
                .低音增益Db = 2.0F,
                .限幅 = True,
                .限幅阈值Db = -1.0F,
                .限幅释放Ms = 120.0F}
            Dim 错误 As String = Nothing

            If Not 存储.TrySave("回归测试", 原配置, 错误) Then
                Console.WriteLine("FAIL 用户预设保存：" & 错误)
                失败 += 1
            End If
            If Not 存储.ListNames().Any(Function(name) name = "回归测试") Then
                Console.WriteLine("FAIL 用户预设列表没有保存项")
                失败 += 1
            End If

            Dim 读取配置 As 声航渲染配置 = Nothing
            If Not 存储.TryLoad("回归测试", 读取配置) OrElse 读取配置 Is Nothing OrElse
                Not 原配置.近似等于(读取配置) Then
                Console.WriteLine("FAIL 用户预设读取与配置值不一致")
                失败 += 1
            End If

            Dim 覆盖配置 = 原配置.复制()
            覆盖配置.主增益Db = -9.0F
            If Not 存储.TrySave("回归测试", 覆盖配置, 错误) OrElse
                Not 存储.TryLoad("回归测试", 读取配置) OrElse 读取配置 Is Nothing OrElse
                Not 覆盖配置.近似等于(读取配置) Then
                Console.WriteLine("FAIL 用户预设覆盖没有替换为新配置")
                失败 += 1
            End If
            If Directory.EnumerateFiles(根目录, ".tmp-*.json", SearchOption.TopDirectoryOnly).Any() Then
                Console.WriteLine("FAIL 用户预设覆盖留下临时文件")
                失败 += 1
            End If

            If 存储.TrySave("电影", 原配置, 错误) OrElse 存储.TrySave("含/斜线", 原配置, 错误) Then
                Console.WriteLine("FAIL 用户预设接受了非法名称")
                失败 += 1
            End If
            Dim 越界 = 原配置.复制()
            越界.主增益Db = 99.0F
            If 存储.TrySave("越界", 越界, 错误) Then
                Console.WriteLine("FAIL 用户预设接受了越界配置")
                失败 += 1
            End If

            File.WriteAllText(Path.Combine(根目录, "损坏.json"), "{not-json", System.Text.Encoding.UTF8)
            If 存储.TryLoad("损坏", 读取配置) Then
                Console.WriteLine("FAIL 用户预设接受了损坏 JSON")
                失败 += 1
            End If

            If Not 存储.TryDelete("回归测试", 错误) OrElse 存储.ListNames().Any(Function(name) name = "回归测试") Then
                Console.WriteLine("FAIL 用户预设删除")
                失败 += 1
            End If
            Console.WriteLine(If(失败 = 0, "PASS 用户预设存储回归", $"FAIL 用户预设存储回归：{失败}"))
            Return If(失败 = 0, 0, 1)
        Catch ex As Exception
            Console.WriteLine("FAIL 用户预设存储回归异常：" & ex.ToString())
            Return 1
        Finally
            Try
                If Directory.Exists(根目录) Then Directory.Delete(根目录, True)
            Catch
            End Try
        End Try
    End Function
End Module
