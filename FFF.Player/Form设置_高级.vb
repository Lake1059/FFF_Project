Imports System.Drawing
Imports System.Net
Imports System.Windows.Forms

''' <summary>特殊输出协议页：只渲染模块通过能力 7 注入的设置项。
''' 宿主不认识任何设置项的含义，标题/说明/选项/启用状态都由模块给出；
''' 类型 0 = 布尔开关，类型 1 = 单选，类型 2 = 只读状态行。
''' 页面是否创建由外部能力 7 是否可用决定，本页不写模块缺席/未解锁文案。
''' 布局与常规设置页一致：所有控件 Dock，行高和说明高度由 AutoSize 决定，
''' 只有下拉框使用统一逻辑高度。</summary>
Public Class Form设置_高级
    Inherits System.Windows.Forms.Form

    Private Const 下拉框逻辑高度 As Integer = 32

    Private NotInheritable Class 设置行
        Public ReadOnly 项 As 外部设置项
        Public ReadOnly 面板 As LakeUI.ModernPanel
        Public ReadOnly 标题 As LakeUI.HtmlColorLabel
        Public ReadOnly 说明 As LakeUI.HtmlColorLabel
        Public ReadOnly 勾 As LakeUI.ModernCheckBox
        Public ReadOnly 框 As LakeUI.ModernComboBox

        Public Sub New(项 As 外部设置项, 面板 As LakeUI.ModernPanel,
                       标题 As LakeUI.HtmlColorLabel, 说明 As LakeUI.HtmlColorLabel,
                       勾 As LakeUI.ModernCheckBox, 框 As LakeUI.ModernComboBox)
            Me.项 = 项
            Me.面板 = 面板
            Me.标题 = 标题
            Me.说明 = 说明
            Me.勾 = 勾
            Me.框 = 框
        End Sub
    End Class

    Private ReadOnly 根面板 As New LakeUI.ModernPanel()
    Private ReadOnly 标题 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 行集合 As New List(Of 设置行)()
    Private 正在初始化 As Boolean
    Private 正在更新宽度 As Boolean
    Private 模块实例 As 外部模块实例

    Public Sub New()
        InitializeComponent()
    End Sub

    Private Sub InitializeComponent()
        SuspendLayout()
        AutoScaleDimensions = New SizeF(96F, 96F)
        AutoScaleMode = AutoScaleMode.Dpi
        BackColor = Color.FromArgb(CByte(24), CByte(24), CByte(24))
        ClientSize = New Size(608, 432)
        Font = New Font("Microsoft YaHei UI", 10.0F)
        ForeColor = Color.Silver
        Name = "Form设置_高级"
        Text = "特殊输出协议"

        根面板.BackColor = Color.Transparent
        根面板.BackColor1 = Color.FromArgb(CByte(24), CByte(24), CByte(24))
        根面板.BorderSize = 0
        根面板.Dock = DockStyle.Fill
        根面板.Padding = New Padding(15, 20, 20, 20)
        根面板.Name = "根面板"
        根面板.ScrollBarMode = LakeUI.ModernPanel.ScrollMode.Vertical

        标题.AutoSize = True
        标题.AutoSizeMode = AutoSizeMode.GrowAndShrink
        标题.BackColor = Color.Transparent
        标题.Dock = DockStyle.Top
        标题.ForeColor = Color.FromArgb(CByte(120), CByte(255), CByte(255), CByte(255))
        标题.Margin = New Padding(0)
        标题.Padding = New Padding(0, 0, 0, 12)
        标题.Text = "<span style=""font-size:12; color:Silver"">特殊输出协议</span>"

        根面板.Controls.Add(标题)
        Controls.Add(根面板)
        AddHandler 根面板.ClientSizeChanged, AddressOf 根面板尺寸变化
        AddHandler DpiChanged, AddressOf 页面DPI变化
        AddHandler DpiChangedAfterParent, AddressOf 页面DPI变化后
        ResumeLayout(False)
        PerformLayout()
    End Sub

    ''' <summary>设置外壳每次打开本页时调用：重新向模块要一遍项目与当前值。</summary>
    Public Sub 初始化页面()
        正在初始化 = True
        Try
            If Not IsHandleCreated Then CreateControl()
            根面板.SuspendLayout()
            Try
                清除行()

                Dim 原因 As String = Nothing
                If 模块实例 Is Nothing Then
                    模块实例 = 外部模块接口.尝试装载(原因)
                End If
                If 模块实例 Is Nothing Then Return

                Dim 项列表 As IReadOnlyList(Of 外部设置项) = 模块实例.读取扩展设置(原因)
                If 项列表 Is Nothing OrElse 项列表.Count = 0 Then Return

                Dim 可显示 As New List(Of 外部设置项)()
                For Each 项 In 项列表
                    If 项.类型 = 0UI OrElse 项.类型 = 1UI OrElse 项.类型 = 2UI Then
                        可显示.Add(项)
                    End If
                Next
                If 可显示.Count = 0 Then Return

                渲染行(可显示)
            Finally
                根面板.ResumeLayout(True)
            End Try

            根面板.PerformLayout()
            更新文本换行宽度()
        Finally
            正在初始化 = False
        End Try
    End Sub

    ''' <summary>测试用：不走模块，直接把给定的设置项渲染到页面。</summary>
    Friend Sub 渲染测试项(项列表 As IReadOnlyList(Of 外部设置项))
        正在初始化 = True
        Try
            If Not IsHandleCreated Then CreateControl()
            根面板.SuspendLayout()
            Try
                清除行()
                渲染行(项列表)
            Finally
                根面板.ResumeLayout(True)
            End Try
            根面板.PerformLayout()
            更新文本换行宽度()
        Finally
            正在初始化 = False
        End Try
    End Sub

    Friend ReadOnly Property 内容根面板 As LakeUI.ModernPanel
        Get
            Return 根面板
        End Get
    End Property

    Friend Function 取行面板() As IReadOnlyList(Of LakeUI.ModernPanel)
        Return 行集合.Select(Function(行) 行.面板).ToArray()
    End Function

    Private Sub 渲染行(项列表 As IReadOnlyList(Of 外部设置项))
        Dim 面板列表 As New List(Of Control)()
        For Each 项 In 项列表
            Dim 行 As 设置行
            Select Case 项.类型
                Case 0UI
                    行 = 创建开关行(项)
                Case 1UI
                    行 = 创建选择行(项)
                Case Else
                    行 = 创建状态行(项)
            End Select
            行集合.Add(行)
            面板列表.Add(行.面板)
        Next

        ' Dock.Top 按 z-order 从后往前排：最后加入的控件在最上方。
        ' 倒序加入，使视觉顺序与模块返回顺序一致。
        For i = 面板列表.Count - 1 To 0 Step -1
            根面板.Controls.Add(面板列表(i))
        Next
        ' 标题最后放在 z-order 末尾，保持在所有行之上。
        根面板.Controls.SetChildIndex(标题, 根面板.Controls.Count - 1)
    End Sub

    Private Sub 清除行()
        For Each 行 In 行集合
            根面板.Controls.Remove(行.面板)
            行.面板.Dispose()
        Next
        行集合.Clear()
    End Sub

    Private Function 创建选择行(项 As 外部设置项) As 设置行
        Dim 行面板 = 创建行面板()
        Dim 行标题 = 创建行标题(项.标题, "color:Orange")
        Dim 框 = 创建选择框(项)
        Dim 说明 = 创建说明(项)

        行面板.Controls.Add(说明)
        行面板.Controls.Add(框)
        行面板.Controls.Add(行标题)
        AddHandler 框.SelectedIndexChanged, AddressOf 选择变更
        Return New 设置行(项, 行面板, 行标题, 说明, Nothing, 框)
    End Function

    Private Function 创建开关行(项 As 外部设置项) As 设置行
        Dim 行面板 = 创建行面板()
        Dim 勾 As New LakeUI.ModernCheckBox With {
            .AutoSize = True,
            .BackColor = Color.Transparent,
            .Dock = DockStyle.Top,
            .ForeColor = Color.White,
            .Margin = New Padding(0),
            .Text = 项.标题,
            .Checked = 项.值,
            .Enabled = 项.启用
        }
        Dim 说明 = 创建说明(项)

        行面板.Controls.Add(说明)
        行面板.Controls.Add(勾)
        AddHandler 勾.CheckedChanged, AddressOf 开关变更
        Return New 设置行(项, 行面板, Nothing, 说明, 勾, Nothing)
    End Function

    Private Function 创建状态行(项 As 外部设置项) As 设置行
        Dim 行面板 = 创建行面板()
        Dim 行标题 = 创建行标题(项.标题, "font-size:12; color:Silver")
        Dim 说明 = 创建说明(项, "#D0D0D0")

        行面板.Controls.Add(说明)
        行面板.Controls.Add(行标题)
        Return New 设置行(项, 行面板, 行标题, 说明, Nothing, Nothing)
    End Function

    Private Function 创建行面板() As LakeUI.ModernPanel
        Return New LakeUI.ModernPanel With {
            .BackColor = Color.Transparent,
            .BackColor1 = Color.Transparent,
            .BorderRadius = 0,
            .BorderSize = 0,
            .AutoSize = True,
            .AutoSizeMode = AutoSizeMode.GrowAndShrink,
            .Dock = DockStyle.Top,
            .Margin = New Padding(0),
            .Padding = New Padding(0, 0, 0, 缩放(12))
        }
    End Function

    Private Function 创建行标题(文本 As String, 样式 As String) As LakeUI.HtmlColorLabel
        Return New LakeUI.HtmlColorLabel With {
            .AutoSize = True,
            .AutoSizeMode = AutoSizeMode.GrowAndShrink,
            .BackColor = Color.Transparent,
            .Dock = DockStyle.Top,
            .ForeColor = Color.White,
            .Margin = New Padding(0),
            .Padding = New Padding(0, 0, 0, 缩放(6)),
            .Text = $"<span style=""{样式}"">{编码文本(文本)}</span>"
        }
    End Function

    Private Function 创建说明(项 As 外部设置项,
                                Optional 颜色 As String = "#B0B0B0") As LakeUI.HtmlColorLabel
        Dim 说明 As New LakeUI.HtmlColorLabel With {
            .AutoSize = True,
            .AutoSizeMode = AutoSizeMode.GrowAndShrink,
            .BackColor = Color.Transparent,
            .Dock = DockStyle.Top,
            .ForeColor = Color.FromArgb(CByte(176), CByte(176), CByte(176)),
            .LineSpacing = 缩放(3),
            .Margin = New Padding(0),
            .Padding = New Padding(0, 缩放(6), 0, 0),
            .Text = $"<span style=""color:{颜色}"">{编码文本(项.说明)}</span>"
        }
        If String.IsNullOrWhiteSpace(项.说明) Then 说明.Visible = False
        Return 说明
    End Function

    Private Function 创建选择框(项 As 外部设置项) As LakeUI.ModernComboBox
        Dim 框 As New LakeUI.ModernComboBox With {
            .BackColor1 = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220)),
            .BorderRadius = 10,
            .BorderSize = 0,
            .Dock = DockStyle.Top,
            .DropDownBackdropBlurPasses = 2,
            .DropDownBackdropBlurRadius = 30,
            .DropDownBackdropMode = LakeUI.PopupBackdropMode.Auto,
            .DropDownHoverColor = Color.FromArgb(CByte(20), CByte(220), CByte(220), CByte(220)),
            .DropDownMode = LakeUI.ModernComboBox.DropDownDisplayMode.Overlay,
            .DropDownPadding = New Padding(缩放(10)),
            .DropDownSelectedColor = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220)),
            .DropDownSelectedForeColor = Color.White,
            .Height = 下拉框高度,
            .HoverBackColor1 = Color.FromArgb(CByte(60), CByte(220), CByte(220), CByte(220)),
            .Margin = New Padding(0),
            .MaxDropDownItems = 16,
            .Padding = New Padding(缩放(10), 0, 缩放(10), 0),
            .SelectionColor = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220)),
            .ToolTipGap = -1,
            .ToolTipMaxWidth = 缩放(350),
            .ToolTipPadding = New Padding(缩放(15)),
            .WaterTextForeColor = Color.FromArgb(CByte(120), CByte(255), CByte(255), CByte(255))
        }
        If 项.选项 IsNot Nothing Then
            For Each 选项 In 项.选项
                框.Items.Add(选项)
            Next
        End If

        Dim 选择 = 项.选择索引
        If 选择 >= 0 AndAlso 选择 < 框.Items.Count Then
            框.SelectedIndex = 选择
        Else
            框.SelectedIndex = -1
        End If
        框.Enabled = 项.启用 AndAlso 框.Items.Count > 0
        Return 框
    End Function

    Private Function 编码文本(值 As String) As String
        If String.IsNullOrEmpty(值) Then Return String.Empty
        Return WebUtility.HtmlEncode(值).
            Replace(vbCrLf, "<br>").
            Replace(vbLf, "<br>").
            Replace(vbCr, "<br>")
    End Function

    Private Function 缩放(值 As Integer) As Integer
        Dim dpi = DeviceDpi
        If dpi <= 0 Then dpi = 96
        Return CInt(Math.Round(值 * dpi / 96.0R, MidpointRounding.AwayFromZero))
    End Function

    Private ReadOnly Property 下拉框高度 As Integer
        Get
            Return Math.Max(缩放(下拉框逻辑高度), Font.Height + 缩放(12))
        End Get
    End Property

    Private Sub 更新文本换行宽度()
        If 根面板.IsDisposed Then Return
        Dim 可用宽 = Math.Max(200, 根面板.ClientSize.Width - 根面板.Padding.Horizontal)
        For Each 行 In 行集合
            If 行.标题 IsNot Nothing Then
                行.标题.MaximumSize = New Size(可用宽, 0)
            End If
            If 行.说明 IsNot Nothing Then
                行.说明.MaximumSize = New Size(可用宽, 0)
            End If
        Next
    End Sub

    Private Sub 根面板尺寸变化(sender As Object, e As EventArgs)
        If 正在初始化 OrElse 正在更新宽度 Then Return
        正在更新宽度 = True
        Try
            更新文本换行宽度()
        Finally
            正在更新宽度 = False
        End Try
    End Sub

    Private Sub 页面DPI变化(sender As Object, e As DpiChangedEventArgs)
        排队重建布局()
    End Sub

    Private Sub 页面DPI变化后(sender As Object, e As EventArgs)
        排队重建布局()
    End Sub

    Private Sub 排队重建布局()
        If Not IsHandleCreated OrElse IsDisposed Then Return
        BeginInvoke(New Action(AddressOf 重建布局保持滚动))
    End Sub

    Private Sub 重建布局保持滚动()
        If IsDisposed Then Return
        Dim 滚动 = 根面板.VerticalScrollOffset
        初始化页面()
        根面板.PerformLayout()
        根面板.ScrollTo(0, 滚动)
    End Sub

    Private Sub 开关变更(sender As Object, e As EventArgs)
        If 正在初始化 Then Return
        Dim 勾 = TryCast(sender, LakeUI.ModernCheckBox)
        If 勾 Is Nothing Then Return
        Dim 命中 = 行集合.FirstOrDefault(Function(x) x.勾 Is 勾)
        If 命中 Is Nothing OrElse 命中.勾 Is Nothing Then Return

        Dim 原因 As String = Nothing
        If 模块实例 Is Nothing Then
            模块实例 = 外部模块接口.尝试装载(原因)
        End If
        If 模块实例 Is Nothing Then
            回退(勾, 命中.项.值)
            Return
        End If
        Dim 成功 = 模块实例.设置扩展开关(命中.项.标识, 勾.Checked, 原因)
        If Not 成功 Then
            回退(勾, 命中.项.值)
            Return
        End If
        ' 模块的状态行可能在开关动作后变化；延迟重读，
        ' 避免在复选框自己的事件里销毁它的父面板。
        If IsHandleCreated AndAlso Not IsDisposed Then
            BeginInvoke(New Action(AddressOf 刷新页面保持滚动))
        End If
    End Sub

    Private Sub 选择变更(sender As Object, e As EventArgs)
        If 正在初始化 Then Return
        Dim 框 = TryCast(sender, LakeUI.ModernComboBox)
        If 框 Is Nothing Then Return
        Dim 命中 = 行集合.FirstOrDefault(Function(x) x.框 Is 框)
        If 命中 Is Nothing OrElse 命中.框 Is Nothing Then Return
        Dim 新索引 = 框.SelectedIndex
        If 新索引 < 0 Then Return

        Dim 原因 As String = Nothing
        If 模块实例 Is Nothing Then
            模块实例 = 外部模块接口.尝试装载(原因)
        End If
        If 模块实例 Is Nothing Then
            回退选择(框, 命中.项.选择索引)
            Return
        End If
        If Not 模块实例.设置扩展选择(命中.项.标识, CUInt(新索引), 原因) Then
            回退选择(框, 命中.项.选择索引)
            Return
        End If
        If IsHandleCreated AndAlso Not IsDisposed Then
            BeginInvoke(New Action(AddressOf 刷新页面保持滚动))
        End If
    End Sub

    Private Sub 刷新页面保持滚动()
        Dim 滚动 = 根面板.VerticalScrollOffset
        初始化页面()
        根面板.PerformLayout()
        根面板.ScrollTo(0, 滚动)
    End Sub

    Private Sub 回退(勾 As LakeUI.ModernCheckBox, 原值 As Boolean)
        正在初始化 = True
        Try
            勾.Checked = 原值
        Finally
            正在初始化 = False
        End Try
    End Sub

    Private Sub 回退选择(框 As LakeUI.ModernComboBox, 原索引 As Integer)
        正在初始化 = True
        Try
            If 原索引 >= 0 AndAlso 原索引 < 框.Items.Count Then
                框.SelectedIndex = 原索引
            Else
                框.SelectedIndex = -1
            End If
        Finally
            正在初始化 = False
        End Try
    End Sub

    Protected Overrides Sub Dispose(disposing As Boolean)
        If disposing AndAlso 模块实例 IsNot Nothing Then
            模块实例.Dispose()
            模块实例 = Nothing
        End If
        MyBase.Dispose(disposing)
    End Sub
End Class
