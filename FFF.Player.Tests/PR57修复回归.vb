Imports System
Imports System.IO
Imports System.Reflection
Imports FFF.Player

''' <summary>PR #57 修复的纯逻辑回归：包归属哨兵、模块注入显示名、模块文本原样解码。
''' 跑法：FFF.Player.Tests.exe --pr57-fixes-regression</summary>
Friend Module PR57修复回归

    Private 失败数 As Integer
    Private 用例数 As Integer

    Friend Function 运行() As Integer
        失败数 = 0
        用例数 = 0
        测包归属哨兵()
        测下载目录护栏()
        测直通图层文本()
        测模块文本注入()
        测HDR额外注入()
        测显示面契约()
        Console.WriteLine()
        Console.WriteLine($"PR57 修复回归：{用例数} 条，失败 {失败数} 条")
        Return If(失败数 = 0, 0, 1)
    End Function

    Private Sub 检查(名称 As String, 实际 As String, 期望 As String)
        用例数 += 1
        If String.Equals(实际, 期望, StringComparison.Ordinal) Then
            Console.WriteLine($"ok    {名称}")
        Else
            失败数 += 1
            Console.WriteLine($"FAIL  {名称}    期望=""{期望}""  实际=""{实际}""")
        End If
    End Sub

    Private Sub 检查(名称 As String, 实际 As Boolean, 期望 As Boolean)
        用例数 += 1
        If 实际 = 期望 Then
            Console.WriteLine($"ok    {名称}")
        Else
            失败数 += 1
            Console.WriteLine($"FAIL  {名称}    期望={期望}  实际={实际}")
        End If
    End Sub

    Private Sub 检查(名称 As String, 实际 As Integer, 期望 As Integer)
        用例数 += 1
        If 实际 = 期望 Then
            Console.WriteLine($"ok    {名称}")
        Else
            失败数 += 1
            Console.WriteLine($"FAIL  {名称}    期望={期望}  实际={实际}")
        End If
    End Sub

    Private Sub 检查(名称 As String, 实际 As Type, 期望 As Type)
        用例数 += 1
        If 实际 Is 期望 Then
            Console.WriteLine($"ok    {名称}")
        Else
            失败数 += 1
            Console.WriteLine($"FAIL  {名称}    期望={期望}  实际={实际}")
        End If
    End Sub

    ''' <summary>P1-2：只有本程序写的哨兵才算归属；外来/损坏/缺失一律不认。</summary>
    Private Sub 测包归属哨兵()
        Dim 目录 = Path.Combine(AppContext.BaseDirectory, "pr57-test-" & Guid.NewGuid().ToString("N"))
        Try
            检查("写哨兵成功", Ai字幕包.写归属哨兵(目录, "测试包"), True)
            检查("哨兵文件存在", File.Exists(Path.Combine(目录, Ai字幕包.哨兵文件名)), True)
            检查("读回归属", Ai字幕包.读取哨兵归属(目录), Ai字幕包.哨兵归属)
            检查("有归属哨兵", Ai字幕包.有归属哨兵(目录), True)

            File.WriteAllText(Path.Combine(目录, Ai字幕包.哨兵文件名),
                "{""owner"": ""OtherApp""}", Text.Encoding.UTF8)
            检查("外来 owner 不算归属", Ai字幕包.有归属哨兵(目录), False)
            检查("外来 owner 原样读出", Ai字幕包.读取哨兵归属(目录), "OtherApp")

            File.WriteAllText(Path.Combine(目录, Ai字幕包.哨兵文件名), "{ broken", Text.Encoding.UTF8)
            检查("损坏哨兵不认", Ai字幕包.有归属哨兵(目录), False)
            检查("损坏哨兵答 Nothing", Ai字幕包.读取哨兵归属(目录), CStr(Nothing))

            File.Delete(Path.Combine(目录, Ai字幕包.哨兵文件名))
            检查("缺失哨兵不认", Ai字幕包.有归属哨兵(目录), False)
        Finally
            Try
                If Directory.Exists(目录) Then Directory.Delete(目录, True)
            Catch
            End Try
        End Try
    End Sub

    ''' <summary>P1-2：盘符根/用户主目录/有杂物的目录必须拒绝；空目录与归属包目录放行。</summary>
    Private Sub 测下载目录护栏()
        Dim 方法 = GetType(Ai字幕包下载器).GetMethod("校验下载目标",
            BindingFlags.NonPublic Or BindingFlags.Static)
        检查("找到校验方法", 方法 IsNot Nothing, True)
        If 方法 Is Nothing Then Return

        Dim 根 = Path.Combine(AppContext.BaseDirectory, "guard-test-" & Guid.NewGuid().ToString("N"))
        Dim 空目录 = Path.Combine(根, "empty")
        Dim 杂物目录 = Path.Combine(根, "mixed")
        Dim 哨兵目录 = Path.Combine(根, "owned")
        Try
            Directory.CreateDirectory(空目录)
            Directory.CreateDirectory(杂物目录)
            File.WriteAllText(Path.Combine(杂物目录, "note.txt"), "user data", Text.Encoding.UTF8)
            Directory.CreateDirectory(哨兵目录)
            Ai字幕包.写归属哨兵(哨兵目录, "测试包")

            检查("空路径被拒", 调用校验(方法, ""), "下载目录为空。")
            Dim 盘根 = Path.GetPathRoot(Path.GetFullPath(AppContext.BaseDirectory))
            检查("盘符根被拒", 调用校验(方法, 盘根).Contains("盘符根", StringComparison.Ordinal), True)
            Dim 主目录 = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile)
            If Not String.IsNullOrWhiteSpace(主目录) Then
                检查("用户主目录被拒", 调用校验(方法, 主目录).Contains("主目录", StringComparison.Ordinal), True)
            End If
            检查("不存在目录放行", 调用校验(方法, Path.Combine(根, "not-yet")), "")
            检查("空目录放行", 调用校验(方法, 空目录), "")
            检查("杂物目录被拒",
                调用校验(方法, 杂物目录).Contains("其它文件", StringComparison.Ordinal), True)
            检查("归属包目录放行", 调用校验(方法, 哨兵目录), "")
        Finally
            Try
                If Directory.Exists(根) Then Directory.Delete(根, True)
            Catch
            End Try
        End Try
    End Sub

    Private Function 调用校验(方法 As MethodInfo, 路径 As String) As String
        Return CStr(方法.Invoke(Nothing, New Object() {路径}))
    End Function
    ''' <summary>直通行只显示模块注入的显示名；模块没给名称也报中性“已接管”，不造格式名。</summary>
    Private Sub 测直通图层文本()
        检查("未接管答空串", 播放器控制器.直通图层文本(0, "模块显示名"), "")
        检查("模块显示名原样上屏", 播放器控制器.直通图层文本(1, "模块显示名"), "模块显示名")
        检查("模块名两端空白裁掉", 播放器控制器.直通图层文本(1, "  模块显示名  "), "模块显示名")
        检查("模块没说名称报已接管", 播放器控制器.直通图层文本(1, ""), "已接管")
        检查("模块名全空白报已接管", 播放器控制器.直通图层文本(1, "   "), "已接管")
    End Sub

    ''' <summary>模块文本按 UTF-8 原样解码、NUL 截断；宿主只搬运不改写。</summary>
    Private Sub 测模块文本注入()
        检查("Nothing 答空", 外部模块接口.注入文本(Nothing), "")
        检查("全零答空", 外部模块接口.注入文本(New Byte() {0, 0, 0}), "")
        检查("NUL 截断", 外部模块接口.注入文本(New Byte() {65, 0, 66}), "A")
        检查("UTF-8 原样", 外部模块接口.注入文本(System.Text.Encoding.UTF8.GetBytes("模块自述文本")),
            "模块自述文本")
    End Sub

    ''' <summary>HDR 行简洁口径：只留基础规格、动态状态、峰值与回退提示。</summary>
    Private Sub 测HDR额外注入()
        检查("模块缺席只留基础", 播放器信息图层呈现器.HDR行文本("HDR10 PQ", "", "", ""),
            "HDR10 PQ")
        检查("HDR10+ 简明行",
            播放器信息图层呈现器.HDR行文本("HDR10+ PQ v1", "动态元数据已应用", "逐帧峰值 504尼特", ""),
            "HDR10+ PQ v1   动态元数据已应用   逐帧峰值 504尼特")
        检查("源峰值文案", 播放器信息图层呈现器.HDR峰值段(697UI, False, 0UI), "源峰值 697尼特")
        检查("零峰值不显示", 播放器信息图层呈现器.HDR峰值段(0UI, False, 0UI), "")
        检查("逐帧峰值文案", 播放器信息图层呈现器.HDR峰值段(0UI, True, 504UI), "逐帧峰值 504尼特")
        检查("源峰值与逐帧峰值并列",
            播放器信息图层呈现器.HDR峰值段(723UI, True, 1811UI),
            "源峰值 723尼特   逐帧峰值 1811尼特")
        检查("逐帧峰值单独显示",
            播放器信息图层呈现器.HDR峰值段(0UI, True, 1811UI), "逐帧峰值 1811尼特")
        检查("模块峰值由模块注入显示",
            播放器信息图层呈现器.HDR峰值段(0UI, False, 0UI, True, 1811UI),
            "模块峰值 1811尼特 逐帧")
        检查("显示目标显示",
            播放器信息图层呈现器.HDR峰值段(0UI, False, 0UI, False, 0UI, True, 1000UI),
            "显示目标 1000尼特")
        检查("源峰值与逐帧/模块/显示目标并列",
            播放器信息图层呈现器.HDR峰值段(723UI, True, 1811UI, True, 1500UI, True, 1000UI),
            "源峰值 723尼特   逐帧峰值 1811尼特   模块峰值 1500尼特 逐帧   显示目标 1000尼特")
        检查("HDR 行含模块峰值与显示目标",
            播放器信息图层呈现器.HDR行文本("HDR P5", "动态元数据已应用",
                播放器信息图层呈现器.HDR峰值段(0UI, True, 1811UI, True, 1500UI, True, 1000UI), ""),
            "HDR P5   动态元数据已应用   逐帧峰值 1811尼特   模块峰值 1500尼特 逐帧   显示目标 1000尼特")
        ' SDR 锁存可被任意非 SDR 快照纠正；其余只接受升为更具体的动态格式，不回落。
        检查("规格采纳:SDR→HLG", 播放器信息图层呈现器.HDR规格可采纳(HDR格式.SDR, HDR格式.HLG), True)
        检查("规格采纳:SDR→HDR10", 播放器信息图层呈现器.HDR规格可采纳(HDR格式.SDR, HDR格式.HDR10), True)
        检查("规格采纳:HLG→HDR10+", 播放器信息图层呈现器.HDR规格可采纳(HDR格式.HLG, HDR格式.HDR10Plus), True)
        检查("规格采纳:HDR10→Vivid", 播放器信息图层呈现器.HDR规格可采纳(HDR格式.HDR10, HDR格式.HDRVivid), True)
        检查("规格采纳:HDR10+不回落HDR10", 播放器信息图层呈现器.HDR规格可采纳(HDR格式.HDR10Plus, HDR格式.HDR10), False)
        检查("规格采纳:Vivid不回落HLG", 播放器信息图层呈现器.HDR规格可采纳(HDR格式.HDRVivid, HDR格式.HLG), False)
        检查("规格采纳:同规格不重复", 播放器信息图层呈现器.HDR规格可采纳(HDR格式.HLG, HDR格式.HLG), False)
        检查("规格采纳:SDR不采纳SDR", 播放器信息图层呈现器.HDR规格可采纳(HDR格式.SDR, HDR格式.SDR), False)
        检查("规格采纳:动态失效后 HDR10+ 回落 HDR10",
            播放器信息图层呈现器.HDR规格可采纳(HDR格式.HDR10Plus, HDR格式.HDR10, False), True)
        检查("规格采纳:动态失效后 Vivid 回落 HLG",
            播放器信息图层呈现器.HDR规格可采纳(HDR格式.HDRVivid, HDR格式.HLG, False), True)
        检查("规格采纳:静态 HLG 不被 HDR10 降级",
            播放器信息图层呈现器.HDR规格可采纳(HDR格式.HLG, HDR格式.HDR10, False), False)
        检查("动态应用:HDR10+ 无曲线仍算已应用",
            播放器信息图层呈现器.动态元数据已应用(True, 0UI, HDR格式.HDR10Plus, HDR处理路径.HDR10Plus动态映射), True)
        检查("动态应用:HDR Vivid 未应用不报已应用",
            播放器信息图层呈现器.动态元数据已应用(True, 0UI, HDR格式.HDRVivid, HDR处理路径.HDRVivid动态映射), False)
        检查("动态应用:HDR Vivid 已应用报已应用",
            播放器信息图层呈现器.动态元数据已应用(True, 1UI, HDR格式.HDRVivid, HDR处理路径.HDRVivid动态映射), True)
        检查("动态应用:杜比模块注入生效报已应用",
            播放器信息图层呈现器.动态元数据已应用(True, 0UI, HDR格式.HDR10, HDR处理路径.外部色彩变换), True)
        检查("动态应用:杜比模块注入在 Vivid 源上同样报已应用",
            播放器信息图层呈现器.动态元数据已应用(True, 0UI, HDR格式.HDRVivid, HDR处理路径.外部色彩变换), True)
        检查("动态应用:动态无效不报已应用",
            播放器信息图层呈现器.动态元数据已应用(False, 1UI, HDR格式.HDR10Plus, HDR处理路径.HDR10Plus动态映射), False)
        ' 原生动态格式的峰值跟随快照刷新，不依赖片内曲线特性位：
        ' HDR10+ v0/v1/v2、Vivid PQ/HLG、2094-50 均取当前源峰值；静态与 SDR 不走这里。
        检查("原生动态峰值:HDR10+ 可用",
            播放器信息图层呈现器.原生动态峰值可用(HDR格式.HDR10Plus, True), True)
        检查("原生动态峰值:Vivid 可用",
            播放器信息图层呈现器.原生动态峰值可用(HDR格式.HDRVivid, True), True)
        检查("原生动态峰值:2094-50 可用",
            播放器信息图层呈现器.原生动态峰值可用(HDR格式.SMPTE2094App5, True), True)
        检查("原生动态峰值:SDR 不走",
            播放器信息图层呈现器.原生动态峰值可用(HDR格式.SDR, True), False)
        检查("原生动态峰值:HDR10 静态不走",
            播放器信息图层呈现器.原生动态峰值可用(HDR格式.HDR10, True), False)
        检查("原生动态峰值:动态无效不走",
            播放器信息图层呈现器.原生动态峰值可用(HDR格式.HDR10Plus, False), False)
        检查("HDR10+ 动态逐帧峰值随快照变化(504→363→331)",
            播放器信息图层呈现器.HDR峰值段(0UI, True, 504UI) <> 播放器信息图层呈现器.HDR峰值段(0UI, True, 331UI), True)
        ' P5 是 IPTPQc2 单层而非 SDR 内容：模块标出 P5 后 HDR 行基础词与输出模式都不得再写 SDR。
        检查("模块档位:P5", 播放器信息图层呈现器.模块档位词("P5"), "P5")
        检查("模块档位:P7 双层FEL", 播放器信息图层呈现器.模块档位词("P7 双层FEL"), "P7")
        检查("模块档位:P8.1", 播放器信息图层呈现器.模块档位词("P8.1"), "P8.1")
        检查("模块档位:P8.4", 播放器信息图层呈现器.模块档位词("P8.4"), "P8.4")
        检查("模块档位:非档位文本答空", 播放器信息图层呈现器.模块档位词("模块等级文本"), "")
        检查("P5 HDR基础规格标 HDR P5",
            播放器信息图层呈现器.HDR基础规格文本(HDR格式.SDR, 0UI, "SDR", "P5"), "HDR P5")
        检查("P5 HDR行不含 SDR",
            播放器信息图层呈现器.HDR行文本(
                播放器信息图层呈现器.HDR基础规格文本(HDR格式.SDR, 0UI, "SDR", "P5"),
                "动态元数据已应用", "逐帧峰值 1811尼特", "").Contains("SDR", StringComparison.Ordinal), False)
        检查("P5 HDR行标 HDR P5",
            播放器信息图层呈现器.HDR行文本(
                播放器信息图层呈现器.HDR基础规格文本(HDR格式.SDR, 0UI, "SDR", "P5"),
                "动态元数据已应用", "逐帧峰值 1811尼特", ""),
            "HDR P5   动态元数据已应用   逐帧峰值 1811尼特")
        检查("P8.1 HDR行源峰值与逐帧峰值并列",
            播放器信息图层呈现器.HDR行文本(
                播放器信息图层呈现器.HDR基础规格文本(HDR格式.HDR10, 0UI, "HDR10", "P8.1"),
                "动态元数据已应用", 播放器信息图层呈现器.HDR峰值段(723UI, True, 1811UI), ""),
            "HDR P8.1   动态元数据已应用   源峰值 723尼特   逐帧峰值 1811尼特")
        检查("P7 FEL 基础规格带 HDR",
            播放器信息图层呈现器.HDR基础规格文本(HDR格式.HDR10, 0UI, "HDR10", "P7 FEL"), "HDR P7 FEL")
        检查("P8.1 基础规格带 HDR",
            播放器信息图层呈现器.HDR基础规格文本(HDR格式.HDR10, 0UI, "HDR10", "P8.1"), "HDR P8.1")
        检查("P8.4 基础规格带 HDR",
            播放器信息图层呈现器.HDR基础规格文本(HDR格式.HLG, 0UI, "HLG", "P8.4"), "HDR P8.4")
        检查("P10 基础规格带 HDR",
            播放器信息图层呈现器.HDR基础规格文本(HDR格式.HDR10, 0UI, "HDR10", "P10"), "HDR P10")
        检查("非档位模块文本不替换基础规格",
            播放器信息图层呈现器.HDR基础规格文本(HDR格式.HDR10, 0UI, "HDR10", "模块等级文本"), "HDR10 PQ")
        检查("HDR10+ 版本后缀仍在",
            播放器信息图层呈现器.HDR基础规格文本(HDR格式.HDR10Plus, 0UI, "HDR10+", ""), "HDR10+ PQ")
        检查("P5 视为 HDR 源",
            播放器信息图层呈现器.视为HDR源(False, "P5"), True)
        检查("普通 SDR 不视为 HDR 源",
            播放器信息图层呈现器.视为HDR源(False, ""), False)
    End Sub

    ''' <summary>模块注入面必须存在：内容描述、合成文本、直通名称都从模块来，宿主只显示。</summary>
    Private Sub 测显示面契约()
        Dim 控制器 = GetType(播放器控制器)
        Dim 会话 = GetType(播放器会话)
        Dim 图层 = GetType(播放器信息图层呈现器)
        Dim 全查 = BindingFlags.Public Or BindingFlags.NonPublic Or BindingFlags.Instance Or BindingFlags.Static

        检查("控制器有模块内容描述入口",
            控制器.GetMethod("读取色彩变换内容描述", 全查) IsNot Nothing, True)
        检查("控制器有模块合成文本入口",
            控制器.GetMethod("读取色彩变换合成文本", 全查) IsNot Nothing, True)
        检查("会话有模块内容描述属性",
            会话.GetProperty("色彩变换内容描述", 全查) IsNot Nothing, True)
        检查("会话有模块合成文本属性",
            会话.GetProperty("色彩变换合成文本", 全查) IsNot Nothing, True)

        Dim 有合成参数 = False
        For Each 构造 In 图层.GetConstructors(BindingFlags.Public Or BindingFlags.NonPublic Or BindingFlags.Instance)
            For Each 参数 In 构造.GetParameters()
                If 参数.Name = "合成文本提供器" Then 有合成参数 = True
            Next
        Next
        检查("信息图层有模块合成文本提供器", 有合成参数, True)

        Dim 直通方法 = 会话.GetMethod("读取音频直通状态", 全查)
        检查("直通读数存在", 直通方法 IsNot Nothing, True)
        If 直通方法 IsNot Nothing Then
            Dim 返回参数 = 直通方法.ReturnType.GetGenericArguments()
            检查("直通读数返回五元组", 返回参数.Length, 5)
            检查("直通读数第四位是模块名", 返回参数(3), GetType(String))
        End If

        Dim 纯映射 = 控制器.GetMethod("直通图层文本", 全查)
        检查("直通映射存在", 纯映射 IsNot Nothing, True)
        If 纯映射 IsNot Nothing Then
            Dim 参数 = 纯映射.GetParameters()
            检查("直通映射只收生效+模块名", 参数.Length, 2)
            检查("直通映射第二参数是模块名", 参数(1).ParameterType, GetType(String))
        End If
    End Sub

End Module
