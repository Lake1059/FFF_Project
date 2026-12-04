Imports System.Drawing
Imports System.Windows.Forms

''' <summary>特殊输出协议页：只渲染模块通过能力 7 注入的设置项。
''' 宿主不认识任何设置项的含义，标题/说明/选项/启用状态都由模块给出；
''' 类型 0 = 布尔开关，类型 1 = 单选，类型 2 = 只读状态行。
''' 页面是否创建由外部能力 7 是否可用决定，本页不写模块缺席/未解锁文案。</summary>
Public Class Form设置_高级
    Inherits System.Windows.Forms.Form

    Private NotInheritable Class 设置行
        Public ReadOnly 项 As 外部设置项
        Public ReadOnly 勾 As LakeUI.ModernCheckBox
        Public ReadOnly 框 As LakeUI.ModernComboBox

        Public Sub New(项 As 外部设置项, 勾 As LakeUI.ModernCheckBox,
                       框 As LakeUI.ModernComboBox)
            Me.项 = 项
            Me.勾 = 勾
            Me.框 = 框
        End Sub
    End Class

    Private ReadOnly 根面板 As New LakeUI.ModernPanel()
    Private ReadOnly 标题 As New LakeUI.HtmlColorLabel()
    Private ReadOnly 列表 As New FlowLayoutPanel()
    Private ReadOnly 行集合 As New List(Of 设置行)
    Private 正在初始化 As Boolean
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

        标题.AutoSize = True
        标题.AutoSizeMode = AutoSizeMode.GrowAndShrink
        标题.BackColor = Color.Transparent
        标题.Dock = DockStyle.Top
        标题.ForeColor = Color.FromArgb(CByte(120), CByte(255), CByte(255), CByte(255))
        标题.Margin = New Padding(2)
        标题.Padding = New Padding(0, 0, 0, 12)
        标题.Text = "<span style=""font-size:12; color:Silver"">特殊输出协议</span>"

        列表.AutoScroll = True
        列表.BackColor = Color.Transparent
        列表.Dock = DockStyle.Fill
        列表.FlowDirection = FlowDirection.TopDown
        列表.Margin = New Padding(0)
        列表.Name = "列表"
        列表.Padding = New Padding(0, 4, 0, 4)
        列表.WrapContents = False
        AddHandler 列表.ClientSizeChanged, AddressOf 列表尺寸变化

        根面板.Controls.Add(列表)
        根面板.Controls.Add(标题)
        Controls.Add(根面板)
        ResumeLayout(False)
        PerformLayout()
    End Sub

    ''' <summary>设置外壳每次打开本页时调用：重新向模块要一遍项目与当前值。</summary>
    Public Sub 初始化页面()
        正在初始化 = True
        Try
            列表.SuspendLayout()
            For Each 旧 As Control In 列表.Controls.Cast(Of Control)().ToArray()
                列表.Controls.Remove(旧)
                旧.Dispose()
            Next
            行集合.Clear()

            Dim 原因 As String = Nothing
            Dim 项列表 As IReadOnlyList(Of 外部设置项) = Nothing
            If 模块实例 Is Nothing Then
                模块实例 = 外部模块接口.尝试装载(原因)
            End If
            If 模块实例 Is Nothing Then Return
            项列表 = 模块实例.读取扩展设置(原因)
            If 项列表 Is Nothing OrElse 项列表.Count = 0 Then Return

            For Each 项 In 项列表
                Dim 是开关 = 项.类型 = 0UI
                Dim 是选择 = 项.类型 = 1UI
                Dim 是状态 = 项.类型 = 2UI
                If Not 是开关 AndAlso Not 是选择 AndAlso Not 是状态 Then Continue For

                Dim 行宽 = Math.Max(240, 列表.ClientSize.Width - 24)
                Dim 行高 = If(是选择, 100, If(是开关, 92, 150))
                Dim 行面板 = 创建行面板(项, 行宽, 行高)
                Dim 说明高 = If(是选择, 42, If(是开关, 38, 92))
                Dim 说明 = 创建说明(项, 行宽, 说明高)

                If 是选择 Then
                    Dim 框 = 创建选择框(项)
                    If 框.Items.Count > 0 Then
                        Dim 选择 = 项.选择索引
                        If 选择 >= 0 AndAlso 选择 < 框.Items.Count Then
                            框.SelectedIndex = 选择
                        Else
                            框.SelectedIndex = -1
                        End If
                    End If
                    框.Enabled = 项.启用 AndAlso 框.Items.Count > 0
                    行面板.Controls.Add(说明)
                    行面板.Controls.Add(框)
                    行集合.Add(New 设置行(项, Nothing, 框))
                    AddHandler 框.SelectedIndexChanged, AddressOf 选择变更
                ElseIf 是开关 Then
                    Dim 勾 As New LakeUI.ModernCheckBox With {
                        .AutoSize = False,
                        .Dock = DockStyle.Top,
                        .ForeColor = Color.White,
                        .Height = 28,
                        .Margin = New Padding(0),
                        .Text = 项.标题,
                        .Checked = 项.值,
                        .Enabled = 项.启用
                    }
                    行面板.Controls.Add(说明)
                    行面板.Controls.Add(勾)
                    行集合.Add(New 设置行(项, 勾, Nothing))
                    AddHandler 勾.CheckedChanged, AddressOf 开关变更
                Else
                    Dim 标题标签 As New LakeUI.HtmlColorLabel With {
                        .AutoSize = False,
                        .BackColor = Color.Transparent,
                        .Dock = DockStyle.Top,
                        .ForeColor = Color.White,
                        .Height = 24,
                        .Margin = New Padding(0),
                        .Text = 项.标题,
                        .Width = Math.Max(200, 行宽 - 24)
                    }
                    行面板.Controls.Add(说明)
                    行面板.Controls.Add(标题标签)
                    行集合.Add(New 设置行(项, Nothing, Nothing))
                End If
                列表.Controls.Add(行面板)
            Next
        Finally
            列表.ResumeLayout(True)
            正在初始化 = False
        End Try
    End Sub

    Private Function 创建行面板(项 As 外部设置项, 行宽 As Integer, 行高 As Integer) As LakeUI.ModernPanel
        Return New LakeUI.ModernPanel With {
            .BackColor = Color.Transparent,
            .BackColor1 = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220)),
            .BorderRadius = 10,
            .BorderSize = 0,
            .Margin = New Padding(0, 0, 0, 8),
            .Padding = New Padding(12, 10, 12, 10),
            .Width = 行宽,
            .Height = 行高
        }
    End Function

    Private Function 创建说明(项 As 外部设置项, 行宽 As Integer, 高度 As Integer) As LakeUI.HtmlColorLabel
        Dim 说明 As New LakeUI.HtmlColorLabel With {
            .AutoSize = False,
            .BackColor = Color.Transparent,
            .Dock = DockStyle.Top,
            .ForeColor = Color.FromArgb(CByte(140), CByte(255), CByte(255), CByte(255)),
            .Height = 高度,
            .Margin = New Padding(0),
            .Padding = New Padding(0, 4, 0, 0),
            .Text = 项.说明,
            .Width = Math.Max(200, 行宽 - 24)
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
            .DropDownPadding = New Padding(10),
            .DropDownSelectedColor = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220)),
            .DropDownSelectedForeColor = Color.White,
            .Height = 32,
            .HoverBackColor1 = Color.FromArgb(CByte(60), CByte(220), CByte(220), CByte(220)),
            .Margin = New Padding(0, 2, 0, 0),
            .MaxDropDownItems = 16,
            .Padding = New Padding(10, 0, 10, 0),
            .PrefixForeColor = Color.Orange,
            .PrefixGap = 10,
            .PrefixText = 项.标题,
            .SelectionColor = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220)),
            .ToolTipGap = -1,
            .ToolTipMaxWidth = 350,
            .ToolTipPadding = New Padding(15),
            .WaterTextForeColor = Color.FromArgb(CByte(120), CByte(255), CByte(255), CByte(255))
        }
        If 项.选项 IsNot Nothing Then
            For Each 选项 In 项.选项
                框.Items.Add(选项)
            Next
        End If
        Return 框
    End Function

    Private Sub 列表尺寸变化(sender As Object, e As EventArgs)
        Dim 行宽 = Math.Max(240, 列表.ClientSize.Width - 24)
        For Each 行面板 As Control In 列表.Controls
            行面板.Width = 行宽
            For Each 子 As Control In 行面板.Controls
                If TypeOf 子 Is LakeUI.HtmlColorLabel OrElse TypeOf 子 Is LakeUI.ModernComboBox Then
                    子.Width = Math.Max(200, 行宽 - 24)
                End If
            Next
        Next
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
        Dim 滚动 = 列表.VerticalScroll.Value
        初始化页面()
        列表.VerticalScroll.Value = Math.Min(滚动, 列表.VerticalScroll.Maximum)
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
