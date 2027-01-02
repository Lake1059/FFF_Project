<Global.Microsoft.VisualBasic.CompilerServices.DesignerGenerated()> _
Partial Class Form媒体信息
    Inherits System.Windows.Forms.Form

    'Form 重写 Dispose，以清理组件列表。
    <System.Diagnostics.DebuggerNonUserCode()> _
    Protected Overrides Sub Dispose(ByVal disposing As Boolean)
        Try
            If disposing AndAlso components IsNot Nothing Then
                components.Dispose()
            End If
        Finally
            MyBase.Dispose(disposing)
        End Try
    End Sub

    'Windows 窗体设计器所必需的
    Private components As System.ComponentModel.IContainer

    '注意: 以下过程是 Windows 窗体设计器所必需的
    '可以使用 Windows 窗体设计器修改它。  
    '不要使用代码编辑器修改它。
    <System.Diagnostics.DebuggerStepThrough()> _
    Private Sub InitializeComponent()
        Dim ListColumn3 As LakeUI.UltraDetailListView.ListColumn = New LakeUI.UltraDetailListView.ListColumn()
        ModernPanel1 = New LakeUI.ModernPanel()
        Panel2 = New LakeUI.ModernPanel()
        UltraDetailListView1 = New LakeUI.UltraDetailListView()
        Panel1 = New LakeUI.ModernPanel()
        ModernPanel3 = New LakeUI.ModernPanel()
        输出音频响度计 = New LakeUI.ModernPanel()
        输出EPB_BR = New LakeUI.ExcellentProgressBar()
        JustEmptyControl10 = New LakeUI.JustEmptyControl()
        输出EPB_BL = New LakeUI.ExcellentProgressBar()
        JustEmptyControl9 = New LakeUI.JustEmptyControl()
        输出EPB_SR = New LakeUI.ExcellentProgressBar()
        JustEmptyControl7 = New LakeUI.JustEmptyControl()
        输出EPB_SL = New LakeUI.ExcellentProgressBar()
        JustEmptyControl6 = New LakeUI.JustEmptyControl()
        输出EPB_LFE = New LakeUI.ExcellentProgressBar()
        JustEmptyControl5 = New LakeUI.JustEmptyControl()
        输出EPB_C = New LakeUI.ExcellentProgressBar()
        JustEmptyControl4 = New LakeUI.JustEmptyControl()
        输出EPB_R = New LakeUI.ExcellentProgressBar()
        JustEmptyControl3 = New LakeUI.JustEmptyControl()
        输出EPB_L = New LakeUI.ExcellentProgressBar()
        HCL_音频实时比特率 = New LakeUI.HtmlColorLabel()
        HCL_音频输出格式 = New LakeUI.HtmlColorLabel()
        HCL_音频输入格式 = New LakeUI.HtmlColorLabel()
        HCL_音频编码 = New LakeUI.HtmlColorLabel()
        JustEmptyControl1 = New LakeUI.JustEmptyControl()
        ModernPanel2 = New LakeUI.ModernPanel()
        HCL_视频实时比特率 = New LakeUI.HtmlColorLabel()
        HCL_视频输入帧率和实际渲染 = New LakeUI.HtmlColorLabel()
        HCL_视频输入分辨率和实际渲染 = New LakeUI.HtmlColorLabel()
        HCL_视频输出格式 = New LakeUI.HtmlColorLabel()
        HCL_视频输入格式 = New LakeUI.HtmlColorLabel()
        HCL_视频解码器 = New LakeUI.HtmlColorLabel()
        输入音频响度计 = New LakeUI.ModernPanel()
        输入EPB_BR = New LakeUI.ExcellentProgressBar()
        JustEmptyControl2 = New LakeUI.JustEmptyControl()
        输入EPB_BL = New LakeUI.ExcellentProgressBar()
        JustEmptyControl8 = New LakeUI.JustEmptyControl()
        EPB_SR输入 = New LakeUI.ExcellentProgressBar()
        JustEmptyControl11 = New LakeUI.JustEmptyControl()
        输入EPB_SL = New LakeUI.ExcellentProgressBar()
        JustEmptyControl12 = New LakeUI.JustEmptyControl()
        输入EPB_LFE = New LakeUI.ExcellentProgressBar()
        JustEmptyControl13 = New LakeUI.JustEmptyControl()
        输入EPB_C = New LakeUI.ExcellentProgressBar()
        JustEmptyControl14 = New LakeUI.JustEmptyControl()
        输入EPB_R = New LakeUI.ExcellentProgressBar()
        JustEmptyControl15 = New LakeUI.JustEmptyControl()
        输入EPB_L = New LakeUI.ExcellentProgressBar()
        ModernPanel1.SuspendLayout()
        Panel2.SuspendLayout()
        Panel1.SuspendLayout()
        ModernPanel3.SuspendLayout()
        输出音频响度计.SuspendLayout()
        ModernPanel2.SuspendLayout()
        输入音频响度计.SuspendLayout()
        SuspendLayout()
        ' 
        ' ModernPanel1
        ' 
        ModernPanel1.BackColor = Color.Transparent
        ModernPanel1.BackColor1 = Color.Transparent
        ModernPanel1.TransparentRenderMode = LakeUI.ModernPanel.TransparentRenderModeEnum.SkipWhenFullyTransparent
        ModernPanel1.BorderSize = 0
        ModernPanel1.Controls.Add(Panel2)
        ModernPanel1.Controls.Add(Panel1)
        ModernPanel1.Dock = DockStyle.Fill
        ModernPanel1.Location = New Point(0, 0)
        ModernPanel1.Name = "ModernPanel1"
        ModernPanel1.Size = New Size(784, 621)
        ModernPanel1.TabIndex = 0
        ' 
        ' Panel2
        ' 
        Panel2.BackColor = Color.Transparent
        Panel2.BackColor1 = Color.Transparent
        Panel2.TransparentRenderMode = LakeUI.ModernPanel.TransparentRenderModeEnum.SkipWhenFullyTransparent
        Panel2.BorderSize = 0
        Panel2.Controls.Add(UltraDetailListView1)
        Panel2.Dock = DockStyle.Fill
        Panel2.Location = New Point(361, 0)
        Panel2.Name = "Panel2"
        Panel2.Padding = New Padding(0, 10, 10, 10)
        Panel2.Size = New Size(423, 621)
        Panel2.TabIndex = 1
        ' 
        ' UltraDetailListView1
        ' 
        UltraDetailListView1.BackColor = Color.Transparent
        UltraDetailListView1.BackgroundColor = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220))
        UltraDetailListView1.BorderColor = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220))
        UltraDetailListView1.BorderRadius = 10
        ListColumn3.Width = 300
        ListColumn3.WordWrapHeightFixed = True
        UltraDetailListView1.Columns.Add(ListColumn3)
        UltraDetailListView1.Dock = DockStyle.Fill
        UltraDetailListView1.GroupBackColor = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220))
        UltraDetailListView1.GroupBorderColor = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220))
        UltraDetailListView1.GroupForeColor = Color.Gainsboro
        UltraDetailListView1.HeaderBackColor = Color.Transparent
        UltraDetailListView1.HeaderBorderColor = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220))
        UltraDetailListView1.HeaderForeColor = Color.DarkGray
        UltraDetailListView1.HeaderVisible = False
        UltraDetailListView1.ItemPadding = New Padding(10, 3, 10, 3)
        UltraDetailListView1.ItemSelectedBackColor = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220))
        UltraDetailListView1.Location = New Point(0, 10)
        UltraDetailListView1.Margin = New Padding(2, 2, 2, 2)
        UltraDetailListView1.Name = "UltraDetailListView1"
        UltraDetailListView1.Padding = New Padding(10, 0, 0, 0)
        UltraDetailListView1.ScrollBarThumbColor = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220))
        UltraDetailListView1.ScrollBarThumbHoverColor = Color.FromArgb(CByte(120), CByte(220), CByte(220), CByte(220))
        UltraDetailListView1.ScrollBarTrackColor = Color.FromArgb(CByte(20), CByte(220), CByte(220), CByte(220))
        UltraDetailListView1.SelectionRectBorderColor = Color.FromArgb(CByte(80), CByte(220), CByte(220), CByte(220))
        UltraDetailListView1.SelectionRectFillColor = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220))
        UltraDetailListView1.Size = New Size(413, 601)
        UltraDetailListView1.TabIndex = 2
        ' 
        ' Panel1
        ' 
        Panel1.BackColor = Color.Transparent
        Panel1.BackColor1 = Color.Transparent
        Panel1.TransparentRenderMode = LakeUI.ModernPanel.TransparentRenderModeEnum.SkipWhenFullyTransparent
        Panel1.BorderSize = 0
        Panel1.Controls.Add(ModernPanel3)
        Panel1.Controls.Add(JustEmptyControl1)
        Panel1.Controls.Add(ModernPanel2)
        Panel1.Dock = DockStyle.Left
        Panel1.Location = New Point(0, 0)
        Panel1.Name = "Panel1"
        Panel1.Padding = New Padding(10)
        Panel1.Size = New Size(361, 621)
        Panel1.TabIndex = 0
        ' 
        ' ModernPanel3
        ' 
        ModernPanel3.BackColor1 = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220))
        ModernPanel3.BorderColor = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220))
        ModernPanel3.BorderRadius = 10
        ModernPanel3.Controls.Add(输出音频响度计)
        ModernPanel3.Controls.Add(HCL_音频输出格式)
        ModernPanel3.Controls.Add(输入音频响度计)
        ModernPanel3.Controls.Add(HCL_音频输入格式)
        ModernPanel3.Controls.Add(HCL_音频实时比特率)
        ModernPanel3.Controls.Add(HCL_音频编码)
        ModernPanel3.Dock = DockStyle.Fill
        ModernPanel3.Location = New Point(10, 178)
        ModernPanel3.Name = "ModernPanel3"
        ModernPanel3.Padding = New Padding(10)
        ModernPanel3.Size = New Size(341, 433)
        ModernPanel3.TabIndex = 2
        ' 
        ' 输出音频响度计
        ' 
        输出音频响度计.BackColor = Color.Transparent
        输出音频响度计.BackColor1 = Color.Transparent
        输出音频响度计.TransparentRenderMode = LakeUI.ModernPanel.TransparentRenderModeEnum.SkipWhenFullyTransparent
        输出音频响度计.BorderSize = 0
        输出音频响度计.Controls.Add(输出EPB_BR)
        输出音频响度计.Controls.Add(JustEmptyControl10)
        输出音频响度计.Controls.Add(输出EPB_BL)
        输出音频响度计.Controls.Add(JustEmptyControl9)
        输出音频响度计.Controls.Add(输出EPB_SR)
        输出音频响度计.Controls.Add(JustEmptyControl7)
        输出音频响度计.Controls.Add(输出EPB_SL)
        输出音频响度计.Controls.Add(JustEmptyControl6)
        输出音频响度计.Controls.Add(输出EPB_LFE)
        输出音频响度计.Controls.Add(JustEmptyControl5)
        输出音频响度计.Controls.Add(输出EPB_C)
        输出音频响度计.Controls.Add(JustEmptyControl4)
        输出音频响度计.Controls.Add(输出EPB_R)
        输出音频响度计.Controls.Add(JustEmptyControl3)
        输出音频响度计.Controls.Add(输出EPB_L)
        输出音频响度计.Dock = DockStyle.Fill
        输出音频响度计.Location = New Point(15, 263)
        输出音频响度计.Name = "输出音频响度计"
        输出音频响度计.Size = New Size(310, 154)
        输出音频响度计.TabIndex = 5
        ' 
        ' 输出EPB_BR
        ' 
        输出EPB_BR.BackColor = Color.Transparent
        输出EPB_BR.BackColor1 = Color.FromArgb(CByte(120), CByte(0), CByte(0), CByte(0))
        输出EPB_BR.BorderRadius = 5
        输出EPB_BR.Dock = DockStyle.Left
        输出EPB_BR.FillColor = Color.FromArgb(CByte(160), CByte(154), CByte(205), CByte(50))
        输出EPB_BR.FillColor2 = Color.Empty
        输出EPB_BR.FillGradientColor = Color.DarkRed
        输出EPB_BR.FillGradientOrientation = Vortice.Direct2D1.Orientation.Default
        输出EPB_BR.Font = New Font("Microsoft YaHei UI", 9F)
        输出EPB_BR.ForeColor = Color.White
        输出EPB_BR.Location = New Point(280, 0)
        输出EPB_BR.Margin = New Padding(0, 0, 0, 5)
        输出EPB_BR.MarkerColor = Color.Violet
        输出EPB_BR.MarkerValue = -12
        输出EPB_BR.Maximum = 0
        输出EPB_BR.Minimum = -60
        输出EPB_BR.Name = "输出EPB_BR"
        输出EPB_BR.Orientation = LakeUI.ExcellentProgressBar.BarOrientationEnum.Vertical
        输出EPB_BR.Size = New Size(30, 154)
        输出EPB_BR.TabIndex = 63
        输出EPB_BR.Text = "BR"
        输出EPB_BR.TextAlign = ContentAlignment.BottomCenter
        输出EPB_BR.TextPadding = New Padding(0, 0, 0, 5)
        输出EPB_BR.TrackColor = Color.Empty
        输出EPB_BR.Value = -23
        ' 
        ' JustEmptyControl10
        ' 
        JustEmptyControl10.BackColor = Color.Transparent
        JustEmptyControl10.Dock = DockStyle.Left
        JustEmptyControl10.Location = New Point(270, 0)
        JustEmptyControl10.Name = "JustEmptyControl10"
        JustEmptyControl10.Size = New Size(10, 154)
        JustEmptyControl10.TabIndex = 62
        ' 
        ' 输出EPB_BL
        ' 
        输出EPB_BL.BackColor = Color.Transparent
        输出EPB_BL.BackColor1 = Color.FromArgb(CByte(120), CByte(0), CByte(0), CByte(0))
        输出EPB_BL.BorderRadius = 5
        输出EPB_BL.Dock = DockStyle.Left
        输出EPB_BL.FillColor = Color.FromArgb(CByte(160), CByte(154), CByte(205), CByte(50))
        输出EPB_BL.FillColor2 = Color.Empty
        输出EPB_BL.FillGradientColor = Color.DarkRed
        输出EPB_BL.FillGradientOrientation = Vortice.Direct2D1.Orientation.Default
        输出EPB_BL.Font = New Font("Microsoft YaHei UI", 9F)
        输出EPB_BL.ForeColor = Color.White
        输出EPB_BL.Location = New Point(240, 0)
        输出EPB_BL.Margin = New Padding(0, 0, 0, 5)
        输出EPB_BL.MarkerColor = Color.Violet
        输出EPB_BL.MarkerValue = -12
        输出EPB_BL.Maximum = 0
        输出EPB_BL.Minimum = -60
        输出EPB_BL.Name = "输出EPB_BL"
        输出EPB_BL.Orientation = LakeUI.ExcellentProgressBar.BarOrientationEnum.Vertical
        输出EPB_BL.Size = New Size(30, 154)
        输出EPB_BL.TabIndex = 61
        输出EPB_BL.Text = "BL"
        输出EPB_BL.TextAlign = ContentAlignment.BottomCenter
        输出EPB_BL.TextPadding = New Padding(0, 0, 0, 5)
        输出EPB_BL.TrackColor = Color.Empty
        输出EPB_BL.Value = -23
        ' 
        ' JustEmptyControl9
        ' 
        JustEmptyControl9.BackColor = Color.Transparent
        JustEmptyControl9.Dock = DockStyle.Left
        JustEmptyControl9.Location = New Point(230, 0)
        JustEmptyControl9.Name = "JustEmptyControl9"
        JustEmptyControl9.Size = New Size(10, 154)
        JustEmptyControl9.TabIndex = 60
        ' 
        ' 输出EPB_SR
        ' 
        输出EPB_SR.BackColor = Color.Transparent
        输出EPB_SR.BackColor1 = Color.FromArgb(CByte(120), CByte(0), CByte(0), CByte(0))
        输出EPB_SR.BorderRadius = 5
        输出EPB_SR.Dock = DockStyle.Left
        输出EPB_SR.FillColor = Color.FromArgb(CByte(160), CByte(154), CByte(205), CByte(50))
        输出EPB_SR.FillColor2 = Color.Empty
        输出EPB_SR.FillGradientColor = Color.DarkRed
        输出EPB_SR.FillGradientOrientation = Vortice.Direct2D1.Orientation.Default
        输出EPB_SR.Font = New Font("Microsoft YaHei UI", 9F)
        输出EPB_SR.ForeColor = Color.White
        输出EPB_SR.Location = New Point(200, 0)
        输出EPB_SR.Margin = New Padding(0, 0, 0, 5)
        输出EPB_SR.MarkerColor = Color.Violet
        输出EPB_SR.MarkerValue = -12
        输出EPB_SR.Maximum = 0
        输出EPB_SR.Minimum = -60
        输出EPB_SR.Name = "输出EPB_SR"
        输出EPB_SR.Orientation = LakeUI.ExcellentProgressBar.BarOrientationEnum.Vertical
        输出EPB_SR.Size = New Size(30, 154)
        输出EPB_SR.TabIndex = 59
        输出EPB_SR.Text = "SR"
        输出EPB_SR.TextAlign = ContentAlignment.BottomCenter
        输出EPB_SR.TextPadding = New Padding(0, 0, 0, 5)
        输出EPB_SR.TrackColor = Color.Empty
        输出EPB_SR.Value = -23
        ' 
        ' JustEmptyControl7
        ' 
        JustEmptyControl7.BackColor = Color.Transparent
        JustEmptyControl7.Dock = DockStyle.Left
        JustEmptyControl7.Location = New Point(190, 0)
        JustEmptyControl7.Name = "JustEmptyControl7"
        JustEmptyControl7.Size = New Size(10, 154)
        JustEmptyControl7.TabIndex = 58
        ' 
        ' 输出EPB_SL
        ' 
        输出EPB_SL.BackColor = Color.Transparent
        输出EPB_SL.BackColor1 = Color.FromArgb(CByte(120), CByte(0), CByte(0), CByte(0))
        输出EPB_SL.BorderRadius = 5
        输出EPB_SL.Dock = DockStyle.Left
        输出EPB_SL.FillColor = Color.FromArgb(CByte(160), CByte(154), CByte(205), CByte(50))
        输出EPB_SL.FillColor2 = Color.Empty
        输出EPB_SL.FillGradientColor = Color.DarkRed
        输出EPB_SL.FillGradientOrientation = Vortice.Direct2D1.Orientation.Default
        输出EPB_SL.Font = New Font("Microsoft YaHei UI", 9F)
        输出EPB_SL.ForeColor = Color.White
        输出EPB_SL.Location = New Point(160, 0)
        输出EPB_SL.Margin = New Padding(0, 0, 0, 5)
        输出EPB_SL.MarkerColor = Color.Violet
        输出EPB_SL.MarkerValue = -12
        输出EPB_SL.Maximum = 0
        输出EPB_SL.Minimum = -60
        输出EPB_SL.Name = "输出EPB_SL"
        输出EPB_SL.Orientation = LakeUI.ExcellentProgressBar.BarOrientationEnum.Vertical
        输出EPB_SL.Size = New Size(30, 154)
        输出EPB_SL.TabIndex = 57
        输出EPB_SL.Text = "SL"
        输出EPB_SL.TextAlign = ContentAlignment.BottomCenter
        输出EPB_SL.TextPadding = New Padding(0, 0, 0, 5)
        输出EPB_SL.TrackColor = Color.Empty
        输出EPB_SL.Value = -23
        ' 
        ' JustEmptyControl6
        ' 
        JustEmptyControl6.BackColor = Color.Transparent
        JustEmptyControl6.Dock = DockStyle.Left
        JustEmptyControl6.Location = New Point(150, 0)
        JustEmptyControl6.Name = "JustEmptyControl6"
        JustEmptyControl6.Size = New Size(10, 154)
        JustEmptyControl6.TabIndex = 56
        ' 
        ' 输出EPB_LFE
        ' 
        输出EPB_LFE.BackColor = Color.Transparent
        输出EPB_LFE.BackColor1 = Color.FromArgb(CByte(120), CByte(0), CByte(0), CByte(0))
        输出EPB_LFE.BorderRadius = 5
        输出EPB_LFE.Dock = DockStyle.Left
        输出EPB_LFE.FillColor = Color.FromArgb(CByte(160), CByte(154), CByte(205), CByte(50))
        输出EPB_LFE.FillColor2 = Color.Empty
        输出EPB_LFE.FillGradientColor = Color.DarkRed
        输出EPB_LFE.FillGradientOrientation = Vortice.Direct2D1.Orientation.Default
        输出EPB_LFE.Font = New Font("Microsoft YaHei UI", 9F)
        输出EPB_LFE.ForeColor = Color.White
        输出EPB_LFE.Location = New Point(120, 0)
        输出EPB_LFE.Margin = New Padding(0, 0, 0, 5)
        输出EPB_LFE.MarkerColor = Color.Violet
        输出EPB_LFE.MarkerValue = -12
        输出EPB_LFE.Maximum = 0
        输出EPB_LFE.Minimum = -60
        输出EPB_LFE.Name = "输出EPB_LFE"
        输出EPB_LFE.Orientation = LakeUI.ExcellentProgressBar.BarOrientationEnum.Vertical
        输出EPB_LFE.Size = New Size(30, 154)
        输出EPB_LFE.TabIndex = 55
        输出EPB_LFE.Text = "LFE"
        输出EPB_LFE.TextAlign = ContentAlignment.BottomCenter
        输出EPB_LFE.TextPadding = New Padding(0, 0, 0, 5)
        输出EPB_LFE.TrackColor = Color.Empty
        输出EPB_LFE.Value = -23
        ' 
        ' JustEmptyControl5
        ' 
        JustEmptyControl5.BackColor = Color.Transparent
        JustEmptyControl5.Dock = DockStyle.Left
        JustEmptyControl5.Location = New Point(110, 0)
        JustEmptyControl5.Name = "JustEmptyControl5"
        JustEmptyControl5.Size = New Size(10, 154)
        JustEmptyControl5.TabIndex = 54
        ' 
        ' 输出EPB_C
        ' 
        输出EPB_C.BackColor = Color.Transparent
        输出EPB_C.BackColor1 = Color.FromArgb(CByte(120), CByte(0), CByte(0), CByte(0))
        输出EPB_C.BorderRadius = 5
        输出EPB_C.Dock = DockStyle.Left
        输出EPB_C.FillColor = Color.FromArgb(CByte(160), CByte(154), CByte(205), CByte(50))
        输出EPB_C.FillColor2 = Color.Empty
        输出EPB_C.FillGradientColor = Color.DarkRed
        输出EPB_C.FillGradientOrientation = Vortice.Direct2D1.Orientation.Default
        输出EPB_C.Font = New Font("Microsoft YaHei UI", 9F)
        输出EPB_C.ForeColor = Color.White
        输出EPB_C.Location = New Point(80, 0)
        输出EPB_C.Margin = New Padding(0, 0, 0, 5)
        输出EPB_C.MarkerColor = Color.Violet
        输出EPB_C.MarkerValue = -12
        输出EPB_C.Maximum = 0
        输出EPB_C.Minimum = -60
        输出EPB_C.Name = "输出EPB_C"
        输出EPB_C.Orientation = LakeUI.ExcellentProgressBar.BarOrientationEnum.Vertical
        输出EPB_C.Size = New Size(30, 154)
        输出EPB_C.TabIndex = 53
        输出EPB_C.Text = "C"
        输出EPB_C.TextAlign = ContentAlignment.BottomCenter
        输出EPB_C.TextPadding = New Padding(0, 0, 0, 5)
        输出EPB_C.TrackColor = Color.Empty
        输出EPB_C.Value = -23
        ' 
        ' JustEmptyControl4
        ' 
        JustEmptyControl4.BackColor = Color.Transparent
        JustEmptyControl4.Dock = DockStyle.Left
        JustEmptyControl4.Location = New Point(70, 0)
        JustEmptyControl4.Name = "JustEmptyControl4"
        JustEmptyControl4.Size = New Size(10, 154)
        JustEmptyControl4.TabIndex = 52
        ' 
        ' 输出EPB_R
        ' 
        输出EPB_R.BackColor = Color.Transparent
        输出EPB_R.BackColor1 = Color.FromArgb(CByte(120), CByte(0), CByte(0), CByte(0))
        输出EPB_R.BorderRadius = 5
        输出EPB_R.Dock = DockStyle.Left
        输出EPB_R.FillColor = Color.FromArgb(CByte(160), CByte(154), CByte(205), CByte(50))
        输出EPB_R.FillColor2 = Color.Empty
        输出EPB_R.FillGradientColor = Color.DarkRed
        输出EPB_R.FillGradientOrientation = Vortice.Direct2D1.Orientation.Default
        输出EPB_R.Font = New Font("Microsoft YaHei UI", 9F)
        输出EPB_R.ForeColor = Color.White
        输出EPB_R.Location = New Point(40, 0)
        输出EPB_R.Margin = New Padding(0, 0, 0, 5)
        输出EPB_R.MarkerColor = Color.Violet
        输出EPB_R.MarkerValue = -12
        输出EPB_R.Maximum = 0
        输出EPB_R.Minimum = -60
        输出EPB_R.Name = "输出EPB_R"
        输出EPB_R.Orientation = LakeUI.ExcellentProgressBar.BarOrientationEnum.Vertical
        输出EPB_R.Size = New Size(30, 154)
        输出EPB_R.TabIndex = 51
        输出EPB_R.Text = "R"
        输出EPB_R.TextAlign = ContentAlignment.BottomCenter
        输出EPB_R.TextPadding = New Padding(0, 0, 0, 5)
        输出EPB_R.TrackColor = Color.Empty
        输出EPB_R.Value = -23
        ' 
        ' JustEmptyControl3
        ' 
        JustEmptyControl3.BackColor = Color.Transparent
        JustEmptyControl3.Dock = DockStyle.Left
        JustEmptyControl3.Location = New Point(30, 0)
        JustEmptyControl3.Name = "JustEmptyControl3"
        JustEmptyControl3.Size = New Size(10, 154)
        JustEmptyControl3.TabIndex = 50
        ' 
        ' 输出EPB_L
        ' 
        输出EPB_L.BackColor = Color.Transparent
        输出EPB_L.BackColor1 = Color.FromArgb(CByte(120), CByte(0), CByte(0), CByte(0))
        输出EPB_L.BorderRadius = 5
        输出EPB_L.Dock = DockStyle.Left
        输出EPB_L.FillColor = Color.FromArgb(CByte(160), CByte(154), CByte(205), CByte(50))
        输出EPB_L.FillColor2 = Color.Empty
        输出EPB_L.FillGradientColor = Color.DarkRed
        输出EPB_L.FillGradientOrientation = Vortice.Direct2D1.Orientation.Default
        输出EPB_L.Font = New Font("Microsoft YaHei UI", 9F)
        输出EPB_L.ForeColor = Color.White
        输出EPB_L.Location = New Point(0, 0)
        输出EPB_L.Margin = New Padding(0, 0, 0, 5)
        输出EPB_L.MarkerColor = Color.Violet
        输出EPB_L.MarkerValue = -12
        输出EPB_L.Maximum = 0
        输出EPB_L.Minimum = -60
        输出EPB_L.Name = "输出EPB_L"
        输出EPB_L.Orientation = LakeUI.ExcellentProgressBar.BarOrientationEnum.Vertical
        输出EPB_L.Size = New Size(30, 154)
        输出EPB_L.TabIndex = 49
        输出EPB_L.Text = "L"
        输出EPB_L.TextAlign = ContentAlignment.BottomCenter
        输出EPB_L.TextPadding = New Padding(0, 0, 0, 5)
        输出EPB_L.TrackColor = Color.Empty
        输出EPB_L.Value = -23
        ' 
        ' HCL_音频实时比特率
        ' 
        HCL_音频实时比特率.AutoSize = True
        HCL_音频实时比特率.AutoSizeMode = AutoSizeMode.GrowAndShrink
        HCL_音频实时比特率.BackColor = Color.Transparent
        HCL_音频实时比特率.Dock = DockStyle.Top
        HCL_音频实时比特率.Location = New Point(15, 37)
        HCL_音频实时比特率.Margin = New Padding(2)
        HCL_音频实时比特率.Name = "HCL_音频实时比特率"
        HCL_音频实时比特率.Padding = New Padding(0, 0, 0, 5)
        HCL_音频实时比特率.Size = New Size(310, 22)
        HCL_音频实时比特率.TabIndex = 4
        HCL_音频实时比特率.Text = "实时比特率："
        ' 
        ' HCL_音频输出格式
        ' 
        HCL_音频输出格式.AutoSize = True
        HCL_音频输出格式.AutoSizeMode = AutoSizeMode.GrowAndShrink
        HCL_音频输出格式.BackColor = Color.Transparent
        HCL_音频输出格式.Dock = DockStyle.Top
        HCL_音频输出格式.Location = New Point(15, 226)
        HCL_音频输出格式.Margin = New Padding(2)
        HCL_音频输出格式.Name = "HCL_音频输出格式"
        HCL_音频输出格式.Padding = New Padding(0, 10, 0, 10)
        HCL_音频输出格式.Size = New Size(310, 37)
        HCL_音频输出格式.TabIndex = 6
        HCL_音频输出格式.Text = "输出格式"
        ' 
        ' HCL_音频输入格式
        ' 
        HCL_音频输入格式.AutoSize = True
        HCL_音频输入格式.AutoSizeMode = AutoSizeMode.GrowAndShrink
        HCL_音频输入格式.BackColor = Color.Transparent
        HCL_音频输入格式.Dock = DockStyle.Top
        HCL_音频输入格式.Location = New Point(15, 59)
        HCL_音频输入格式.Margin = New Padding(2)
        HCL_音频输入格式.Name = "HCL_音频输入格式"
        HCL_音频输入格式.Padding = New Padding(0, 0, 0, 10)
        HCL_音频输入格式.Size = New Size(310, 27)
        HCL_音频输入格式.TabIndex = 1
        HCL_音频输入格式.Text = "输入格式"
        ' 
        ' HCL_音频编码
        ' 
        HCL_音频编码.AutoSize = True
        HCL_音频编码.AutoSizeMode = AutoSizeMode.GrowAndShrink
        HCL_音频编码.BackColor = Color.Transparent
        HCL_音频编码.Dock = DockStyle.Top
        HCL_音频编码.Location = New Point(15, 15)
        HCL_音频编码.Margin = New Padding(2)
        HCL_音频编码.Name = "HCL_音频编码"
        HCL_音频编码.Padding = New Padding(0, 0, 0, 5)
        HCL_音频编码.Size = New Size(310, 22)
        HCL_音频编码.TabIndex = 0
        HCL_音频编码.Text = "音频编码 - WASAPI 共享/独占"
        ' 
        ' JustEmptyControl1
        ' 
        JustEmptyControl1.Dock = DockStyle.Top
        JustEmptyControl1.Location = New Point(10, 168)
        JustEmptyControl1.Name = "JustEmptyControl1"
        JustEmptyControl1.Size = New Size(341, 10)
        JustEmptyControl1.TabIndex = 1
        ' 
        ' ModernPanel2
        ' 
        ModernPanel2.AutoSize = True
        ModernPanel2.BackColor1 = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220))
        ModernPanel2.BorderColor = Color.FromArgb(CByte(40), CByte(220), CByte(220), CByte(220))
        ModernPanel2.BorderRadius = 10
        ModernPanel2.Controls.Add(HCL_视频实时比特率)
        ModernPanel2.Controls.Add(HCL_视频输入帧率和实际渲染)
        ModernPanel2.Controls.Add(HCL_视频输入分辨率和实际渲染)
        ModernPanel2.Controls.Add(HCL_视频输出格式)
        ModernPanel2.Controls.Add(HCL_视频输入格式)
        ModernPanel2.Controls.Add(HCL_视频解码器)
        ModernPanel2.Dock = DockStyle.Top
        ModernPanel2.Location = New Point(10, 10)
        ModernPanel2.Name = "ModernPanel2"
        ModernPanel2.Padding = New Padding(10)
        ModernPanel2.Size = New Size(341, 158)
        ModernPanel2.TabIndex = 0
        ' 
        ' HCL_视频实时比特率
        ' 
        HCL_视频实时比特率.AutoSize = True
        HCL_视频实时比特率.AutoSizeMode = AutoSizeMode.GrowAndShrink
        HCL_视频实时比特率.BackColor = Color.Transparent
        HCL_视频实时比特率.Dock = DockStyle.Top
        HCL_视频实时比特率.Location = New Point(15, 125)
        HCL_视频实时比特率.Margin = New Padding(2)
        HCL_视频实时比特率.Name = "HCL_视频实时比特率"
        HCL_视频实时比特率.Size = New Size(310, 17)
        HCL_视频实时比特率.TabIndex = 4
        HCL_视频实时比特率.Text = "实时比特率"
        ' 
        ' HCL_视频输入帧率和实际渲染
        ' 
        HCL_视频输入帧率和实际渲染.AutoSize = True
        HCL_视频输入帧率和实际渲染.AutoSizeMode = AutoSizeMode.GrowAndShrink
        HCL_视频输入帧率和实际渲染.BackColor = Color.Transparent
        HCL_视频输入帧率和实际渲染.Dock = DockStyle.Top
        HCL_视频输入帧率和实际渲染.Location = New Point(15, 103)
        HCL_视频输入帧率和实际渲染.Margin = New Padding(2)
        HCL_视频输入帧率和实际渲染.Name = "HCL_视频输入帧率和实际渲染"
        HCL_视频输入帧率和实际渲染.Padding = New Padding(0, 0, 0, 5)
        HCL_视频输入帧率和实际渲染.Size = New Size(310, 22)
        HCL_视频输入帧率和实际渲染.TabIndex = 3
        HCL_视频输入帧率和实际渲染.Text = "输入帧率 - 当前实际渲染帧率"
        ' 
        ' HCL_视频输入分辨率和实际渲染
        ' 
        HCL_视频输入分辨率和实际渲染.AutoSize = True
        HCL_视频输入分辨率和实际渲染.AutoSizeMode = AutoSizeMode.GrowAndShrink
        HCL_视频输入分辨率和实际渲染.BackColor = Color.Transparent
        HCL_视频输入分辨率和实际渲染.Dock = DockStyle.Top
        HCL_视频输入分辨率和实际渲染.Location = New Point(15, 81)
        HCL_视频输入分辨率和实际渲染.Margin = New Padding(2)
        HCL_视频输入分辨率和实际渲染.Name = "HCL_视频输入分辨率和实际渲染"
        HCL_视频输入分辨率和实际渲染.Padding = New Padding(0, 0, 0, 5)
        HCL_视频输入分辨率和实际渲染.Size = New Size(310, 22)
        HCL_视频输入分辨率和实际渲染.TabIndex = 2
        HCL_视频输入分辨率和实际渲染.Text = "输入分辨率 - 当前实际渲染分辨率"
        ' 
        ' HCL_视频输出格式
        ' 
        HCL_视频输出格式.AutoSize = True
        HCL_视频输出格式.AutoSizeMode = AutoSizeMode.GrowAndShrink
        HCL_视频输出格式.BackColor = Color.Transparent
        HCL_视频输出格式.Dock = DockStyle.Top
        HCL_视频输出格式.Location = New Point(15, 59)
        HCL_视频输出格式.Margin = New Padding(2)
        HCL_视频输出格式.Name = "HCL_视频输出格式"
        HCL_视频输出格式.Padding = New Padding(0, 0, 0, 5)
        HCL_视频输出格式.Size = New Size(310, 22)
        HCL_视频输出格式.TabIndex = 5
        HCL_视频输出格式.Text = "输出格式"
        ' 
        ' HCL_视频输入格式
        ' 
        HCL_视频输入格式.AutoSize = True
        HCL_视频输入格式.AutoSizeMode = AutoSizeMode.GrowAndShrink
        HCL_视频输入格式.BackColor = Color.Transparent
        HCL_视频输入格式.Dock = DockStyle.Top
        HCL_视频输入格式.Location = New Point(15, 37)
        HCL_视频输入格式.Margin = New Padding(2)
        HCL_视频输入格式.Name = "HCL_视频输入格式"
        HCL_视频输入格式.Padding = New Padding(0, 0, 0, 5)
        HCL_视频输入格式.Size = New Size(310, 22)
        HCL_视频输入格式.TabIndex = 1
        HCL_视频输入格式.Text = "输入格式"
        ' 
        ' HCL_视频解码器
        ' 
        HCL_视频解码器.AutoSize = True
        HCL_视频解码器.AutoSizeMode = AutoSizeMode.GrowAndShrink
        HCL_视频解码器.BackColor = Color.Transparent
        HCL_视频解码器.Dock = DockStyle.Top
        HCL_视频解码器.Location = New Point(15, 15)
        HCL_视频解码器.Margin = New Padding(2)
        HCL_视频解码器.Name = "HCL_视频解码器"
        HCL_视频解码器.Padding = New Padding(0, 0, 0, 5)
        HCL_视频解码器.Size = New Size(310, 22)
        HCL_视频解码器.TabIndex = 0
        HCL_视频解码器.Text = "视频解码器"
        ' 
        ' 输入音频响度计
        ' 
        输入音频响度计.BackColor = Color.Transparent
        输入音频响度计.BackColor1 = Color.Transparent
        输入音频响度计.TransparentRenderMode = LakeUI.ModernPanel.TransparentRenderModeEnum.SkipWhenFullyTransparent
        输入音频响度计.BorderSize = 0
        输入音频响度计.Controls.Add(输入EPB_BR)
        输入音频响度计.Controls.Add(JustEmptyControl2)
        输入音频响度计.Controls.Add(输入EPB_BL)
        输入音频响度计.Controls.Add(JustEmptyControl8)
        输入音频响度计.Controls.Add(EPB_SR输入)
        输入音频响度计.Controls.Add(JustEmptyControl11)
        输入音频响度计.Controls.Add(输入EPB_SL)
        输入音频响度计.Controls.Add(JustEmptyControl12)
        输入音频响度计.Controls.Add(输入EPB_LFE)
        输入音频响度计.Controls.Add(JustEmptyControl13)
        输入音频响度计.Controls.Add(输入EPB_C)
        输入音频响度计.Controls.Add(JustEmptyControl14)
        输入音频响度计.Controls.Add(输入EPB_R)
        输入音频响度计.Controls.Add(JustEmptyControl15)
        输入音频响度计.Controls.Add(输入EPB_L)
        输入音频响度计.Dock = DockStyle.Top
        输入音频响度计.Location = New Point(15, 86)
        输入音频响度计.Name = "输入音频响度计"
        输入音频响度计.Size = New Size(310, 140)
        输入音频响度计.TabIndex = 7
        ' 
        ' 输入EPB_BR
        ' 
        输入EPB_BR.BackColor = Color.Transparent
        输入EPB_BR.BackColor1 = Color.FromArgb(CByte(120), CByte(0), CByte(0), CByte(0))
        输入EPB_BR.BorderRadius = 5
        输入EPB_BR.Dock = DockStyle.Left
        输入EPB_BR.FillColor = Color.FromArgb(CByte(160), CByte(154), CByte(205), CByte(50))
        输入EPB_BR.FillColor2 = Color.Empty
        输入EPB_BR.FillGradientColor = Color.DarkRed
        输入EPB_BR.FillGradientOrientation = Vortice.Direct2D1.Orientation.Default
        输入EPB_BR.Font = New Font("Microsoft YaHei UI", 9F)
        输入EPB_BR.ForeColor = Color.White
        输入EPB_BR.Location = New Point(280, 0)
        输入EPB_BR.Margin = New Padding(0, 0, 0, 5)
        输入EPB_BR.MarkerColor = Color.Violet
        输入EPB_BR.MarkerValue = -12
        输入EPB_BR.Maximum = 0
        输入EPB_BR.Minimum = -60
        输入EPB_BR.Name = "输入EPB_BR"
        输入EPB_BR.Orientation = LakeUI.ExcellentProgressBar.BarOrientationEnum.Vertical
        输入EPB_BR.Size = New Size(30, 140)
        输入EPB_BR.TabIndex = 63
        输入EPB_BR.Text = "BR"
        输入EPB_BR.TextAlign = ContentAlignment.BottomCenter
        输入EPB_BR.TextPadding = New Padding(0, 0, 0, 5)
        输入EPB_BR.TrackColor = Color.Empty
        输入EPB_BR.Value = -23
        ' 
        ' JustEmptyControl2
        ' 
        JustEmptyControl2.BackColor = Color.Transparent
        JustEmptyControl2.Dock = DockStyle.Left
        JustEmptyControl2.Location = New Point(270, 0)
        JustEmptyControl2.Name = "JustEmptyControl2"
        JustEmptyControl2.Size = New Size(10, 140)
        JustEmptyControl2.TabIndex = 62
        ' 
        ' 输入EPB_BL
        ' 
        输入EPB_BL.BackColor = Color.Transparent
        输入EPB_BL.BackColor1 = Color.FromArgb(CByte(120), CByte(0), CByte(0), CByte(0))
        输入EPB_BL.BorderRadius = 5
        输入EPB_BL.Dock = DockStyle.Left
        输入EPB_BL.FillColor = Color.FromArgb(CByte(160), CByte(154), CByte(205), CByte(50))
        输入EPB_BL.FillColor2 = Color.Empty
        输入EPB_BL.FillGradientColor = Color.DarkRed
        输入EPB_BL.FillGradientOrientation = Vortice.Direct2D1.Orientation.Default
        输入EPB_BL.Font = New Font("Microsoft YaHei UI", 9F)
        输入EPB_BL.ForeColor = Color.White
        输入EPB_BL.Location = New Point(240, 0)
        输入EPB_BL.Margin = New Padding(0, 0, 0, 5)
        输入EPB_BL.MarkerColor = Color.Violet
        输入EPB_BL.MarkerValue = -12
        输入EPB_BL.Maximum = 0
        输入EPB_BL.Minimum = -60
        输入EPB_BL.Name = "输入EPB_BL"
        输入EPB_BL.Orientation = LakeUI.ExcellentProgressBar.BarOrientationEnum.Vertical
        输入EPB_BL.Size = New Size(30, 140)
        输入EPB_BL.TabIndex = 61
        输入EPB_BL.Text = "BL"
        输入EPB_BL.TextAlign = ContentAlignment.BottomCenter
        输入EPB_BL.TextPadding = New Padding(0, 0, 0, 5)
        输入EPB_BL.TrackColor = Color.Empty
        输入EPB_BL.Value = -23
        ' 
        ' JustEmptyControl8
        ' 
        JustEmptyControl8.BackColor = Color.Transparent
        JustEmptyControl8.Dock = DockStyle.Left
        JustEmptyControl8.Location = New Point(230, 0)
        JustEmptyControl8.Name = "JustEmptyControl8"
        JustEmptyControl8.Size = New Size(10, 140)
        JustEmptyControl8.TabIndex = 60
        ' 
        ' EPB_SR输入
        ' 
        EPB_SR输入.BackColor = Color.Transparent
        EPB_SR输入.BackColor1 = Color.FromArgb(CByte(120), CByte(0), CByte(0), CByte(0))
        EPB_SR输入.BorderRadius = 5
        EPB_SR输入.Dock = DockStyle.Left
        EPB_SR输入.FillColor = Color.FromArgb(CByte(160), CByte(154), CByte(205), CByte(50))
        EPB_SR输入.FillColor2 = Color.Empty
        EPB_SR输入.FillGradientColor = Color.DarkRed
        EPB_SR输入.FillGradientOrientation = Vortice.Direct2D1.Orientation.Default
        EPB_SR输入.Font = New Font("Microsoft YaHei UI", 9F)
        EPB_SR输入.ForeColor = Color.White
        EPB_SR输入.Location = New Point(200, 0)
        EPB_SR输入.Margin = New Padding(0, 0, 0, 5)
        EPB_SR输入.MarkerColor = Color.Violet
        EPB_SR输入.MarkerValue = -12
        EPB_SR输入.Maximum = 0
        EPB_SR输入.Minimum = -60
        EPB_SR输入.Name = "EPB_SR输入"
        EPB_SR输入.Orientation = LakeUI.ExcellentProgressBar.BarOrientationEnum.Vertical
        EPB_SR输入.Size = New Size(30, 140)
        EPB_SR输入.TabIndex = 59
        EPB_SR输入.Text = "SR"
        EPB_SR输入.TextAlign = ContentAlignment.BottomCenter
        EPB_SR输入.TextPadding = New Padding(0, 0, 0, 5)
        EPB_SR输入.TrackColor = Color.Empty
        EPB_SR输入.Value = -23
        ' 
        ' JustEmptyControl11
        ' 
        JustEmptyControl11.BackColor = Color.Transparent
        JustEmptyControl11.Dock = DockStyle.Left
        JustEmptyControl11.Location = New Point(190, 0)
        JustEmptyControl11.Name = "JustEmptyControl11"
        JustEmptyControl11.Size = New Size(10, 140)
        JustEmptyControl11.TabIndex = 58
        ' 
        ' 输入EPB_SL
        ' 
        输入EPB_SL.BackColor = Color.Transparent
        输入EPB_SL.BackColor1 = Color.FromArgb(CByte(120), CByte(0), CByte(0), CByte(0))
        输入EPB_SL.BorderRadius = 5
        输入EPB_SL.Dock = DockStyle.Left
        输入EPB_SL.FillColor = Color.FromArgb(CByte(160), CByte(154), CByte(205), CByte(50))
        输入EPB_SL.FillColor2 = Color.Empty
        输入EPB_SL.FillGradientColor = Color.DarkRed
        输入EPB_SL.FillGradientOrientation = Vortice.Direct2D1.Orientation.Default
        输入EPB_SL.Font = New Font("Microsoft YaHei UI", 9F)
        输入EPB_SL.ForeColor = Color.White
        输入EPB_SL.Location = New Point(160, 0)
        输入EPB_SL.Margin = New Padding(0, 0, 0, 5)
        输入EPB_SL.MarkerColor = Color.Violet
        输入EPB_SL.MarkerValue = -12
        输入EPB_SL.Maximum = 0
        输入EPB_SL.Minimum = -60
        输入EPB_SL.Name = "输入EPB_SL"
        输入EPB_SL.Orientation = LakeUI.ExcellentProgressBar.BarOrientationEnum.Vertical
        输入EPB_SL.Size = New Size(30, 140)
        输入EPB_SL.TabIndex = 57
        输入EPB_SL.Text = "SL"
        输入EPB_SL.TextAlign = ContentAlignment.BottomCenter
        输入EPB_SL.TextPadding = New Padding(0, 0, 0, 5)
        输入EPB_SL.TrackColor = Color.Empty
        输入EPB_SL.Value = -23
        ' 
        ' JustEmptyControl12
        ' 
        JustEmptyControl12.BackColor = Color.Transparent
        JustEmptyControl12.Dock = DockStyle.Left
        JustEmptyControl12.Location = New Point(150, 0)
        JustEmptyControl12.Name = "JustEmptyControl12"
        JustEmptyControl12.Size = New Size(10, 140)
        JustEmptyControl12.TabIndex = 56
        ' 
        ' 输入EPB_LFE
        ' 
        输入EPB_LFE.BackColor = Color.Transparent
        输入EPB_LFE.BackColor1 = Color.FromArgb(CByte(120), CByte(0), CByte(0), CByte(0))
        输入EPB_LFE.BorderRadius = 5
        输入EPB_LFE.Dock = DockStyle.Left
        输入EPB_LFE.FillColor = Color.FromArgb(CByte(160), CByte(154), CByte(205), CByte(50))
        输入EPB_LFE.FillColor2 = Color.Empty
        输入EPB_LFE.FillGradientColor = Color.DarkRed
        输入EPB_LFE.FillGradientOrientation = Vortice.Direct2D1.Orientation.Default
        输入EPB_LFE.Font = New Font("Microsoft YaHei UI", 9F)
        输入EPB_LFE.ForeColor = Color.White
        输入EPB_LFE.Location = New Point(120, 0)
        输入EPB_LFE.Margin = New Padding(0, 0, 0, 5)
        输入EPB_LFE.MarkerColor = Color.Violet
        输入EPB_LFE.MarkerValue = -12
        输入EPB_LFE.Maximum = 0
        输入EPB_LFE.Minimum = -60
        输入EPB_LFE.Name = "输入EPB_LFE"
        输入EPB_LFE.Orientation = LakeUI.ExcellentProgressBar.BarOrientationEnum.Vertical
        输入EPB_LFE.Size = New Size(30, 140)
        输入EPB_LFE.TabIndex = 55
        输入EPB_LFE.Text = "LFE"
        输入EPB_LFE.TextAlign = ContentAlignment.BottomCenter
        输入EPB_LFE.TextPadding = New Padding(0, 0, 0, 5)
        输入EPB_LFE.TrackColor = Color.Empty
        输入EPB_LFE.Value = -23
        ' 
        ' JustEmptyControl13
        ' 
        JustEmptyControl13.BackColor = Color.Transparent
        JustEmptyControl13.Dock = DockStyle.Left
        JustEmptyControl13.Location = New Point(110, 0)
        JustEmptyControl13.Name = "JustEmptyControl13"
        JustEmptyControl13.Size = New Size(10, 140)
        JustEmptyControl13.TabIndex = 54
        ' 
        ' 输入EPB_C
        ' 
        输入EPB_C.BackColor = Color.Transparent
        输入EPB_C.BackColor1 = Color.FromArgb(CByte(120), CByte(0), CByte(0), CByte(0))
        输入EPB_C.BorderRadius = 5
        输入EPB_C.Dock = DockStyle.Left
        输入EPB_C.FillColor = Color.FromArgb(CByte(160), CByte(154), CByte(205), CByte(50))
        输入EPB_C.FillColor2 = Color.Empty
        输入EPB_C.FillGradientColor = Color.DarkRed
        输入EPB_C.FillGradientOrientation = Vortice.Direct2D1.Orientation.Default
        输入EPB_C.Font = New Font("Microsoft YaHei UI", 9F)
        输入EPB_C.ForeColor = Color.White
        输入EPB_C.Location = New Point(80, 0)
        输入EPB_C.Margin = New Padding(0, 0, 0, 5)
        输入EPB_C.MarkerColor = Color.Violet
        输入EPB_C.MarkerValue = -12
        输入EPB_C.Maximum = 0
        输入EPB_C.Minimum = -60
        输入EPB_C.Name = "输入EPB_C"
        输入EPB_C.Orientation = LakeUI.ExcellentProgressBar.BarOrientationEnum.Vertical
        输入EPB_C.Size = New Size(30, 140)
        输入EPB_C.TabIndex = 53
        输入EPB_C.Text = "C"
        输入EPB_C.TextAlign = ContentAlignment.BottomCenter
        输入EPB_C.TextPadding = New Padding(0, 0, 0, 5)
        输入EPB_C.TrackColor = Color.Empty
        输入EPB_C.Value = -23
        ' 
        ' JustEmptyControl14
        ' 
        JustEmptyControl14.BackColor = Color.Transparent
        JustEmptyControl14.Dock = DockStyle.Left
        JustEmptyControl14.Location = New Point(70, 0)
        JustEmptyControl14.Name = "JustEmptyControl14"
        JustEmptyControl14.Size = New Size(10, 140)
        JustEmptyControl14.TabIndex = 52
        ' 
        ' 输入EPB_R
        ' 
        输入EPB_R.BackColor = Color.Transparent
        输入EPB_R.BackColor1 = Color.FromArgb(CByte(120), CByte(0), CByte(0), CByte(0))
        输入EPB_R.BorderRadius = 5
        输入EPB_R.Dock = DockStyle.Left
        输入EPB_R.FillColor = Color.FromArgb(CByte(160), CByte(154), CByte(205), CByte(50))
        输入EPB_R.FillColor2 = Color.Empty
        输入EPB_R.FillGradientColor = Color.DarkRed
        输入EPB_R.FillGradientOrientation = Vortice.Direct2D1.Orientation.Default
        输入EPB_R.Font = New Font("Microsoft YaHei UI", 9F)
        输入EPB_R.ForeColor = Color.White
        输入EPB_R.Location = New Point(40, 0)
        输入EPB_R.Margin = New Padding(0, 0, 0, 5)
        输入EPB_R.MarkerColor = Color.Violet
        输入EPB_R.MarkerValue = -12
        输入EPB_R.Maximum = 0
        输入EPB_R.Minimum = -60
        输入EPB_R.Name = "输入EPB_R"
        输入EPB_R.Orientation = LakeUI.ExcellentProgressBar.BarOrientationEnum.Vertical
        输入EPB_R.Size = New Size(30, 140)
        输入EPB_R.TabIndex = 51
        输入EPB_R.Text = "R"
        输入EPB_R.TextAlign = ContentAlignment.BottomCenter
        输入EPB_R.TextPadding = New Padding(0, 0, 0, 5)
        输入EPB_R.TrackColor = Color.Empty
        输入EPB_R.Value = -23
        ' 
        ' JustEmptyControl15
        ' 
        JustEmptyControl15.BackColor = Color.Transparent
        JustEmptyControl15.Dock = DockStyle.Left
        JustEmptyControl15.Location = New Point(30, 0)
        JustEmptyControl15.Name = "JustEmptyControl15"
        JustEmptyControl15.Size = New Size(10, 140)
        JustEmptyControl15.TabIndex = 50
        ' 
        ' 输入EPB_L
        ' 
        输入EPB_L.BackColor = Color.Transparent
        输入EPB_L.BackColor1 = Color.FromArgb(CByte(120), CByte(0), CByte(0), CByte(0))
        输入EPB_L.BorderRadius = 5
        输入EPB_L.Dock = DockStyle.Left
        输入EPB_L.FillColor = Color.FromArgb(CByte(160), CByte(154), CByte(205), CByte(50))
        输入EPB_L.FillColor2 = Color.Empty
        输入EPB_L.FillGradientColor = Color.DarkRed
        输入EPB_L.FillGradientOrientation = Vortice.Direct2D1.Orientation.Default
        输入EPB_L.Font = New Font("Microsoft YaHei UI", 9F)
        输入EPB_L.ForeColor = Color.White
        输入EPB_L.Location = New Point(0, 0)
        输入EPB_L.Margin = New Padding(0, 0, 0, 5)
        输入EPB_L.MarkerColor = Color.Violet
        输入EPB_L.MarkerValue = -12
        输入EPB_L.Maximum = 0
        输入EPB_L.Minimum = -60
        输入EPB_L.Name = "输入EPB_L"
        输入EPB_L.Orientation = LakeUI.ExcellentProgressBar.BarOrientationEnum.Vertical
        输入EPB_L.Size = New Size(30, 140)
        输入EPB_L.TabIndex = 49
        输入EPB_L.Text = "L"
        输入EPB_L.TextAlign = ContentAlignment.BottomCenter
        输入EPB_L.TextPadding = New Padding(0, 0, 0, 5)
        输入EPB_L.TrackColor = Color.Empty
        输入EPB_L.Value = -23
        ' 
        ' Form媒体信息
        ' 
        AutoScaleDimensions = New SizeF(96F, 96F)
        AutoScaleMode = AutoScaleMode.Dpi
        BackColor = Color.FromArgb(CByte(24), CByte(24), CByte(24))
        ClientSize = New Size(784, 621)
        Controls.Add(ModernPanel1)
        Font = New Font("Microsoft YaHei UI", 10F)
        ForeColor = Color.Silver
        MaximizeBox = False
        MinimizeBox = False
        MinimumSize = New Size(800, 660)
        Name = "Form媒体信息"
        ShowIcon = False
        ShowInTaskbar = False
        StartPosition = FormStartPosition.Manual
        Text = "媒体信息"
        ModernPanel1.ResumeLayout(False)
        Panel2.ResumeLayout(False)
        Panel1.ResumeLayout(False)
        Panel1.PerformLayout()
        ModernPanel3.ResumeLayout(False)
        ModernPanel3.PerformLayout()
        输出音频响度计.ResumeLayout(False)
        ModernPanel2.ResumeLayout(False)
        ModernPanel2.PerformLayout()
        输入音频响度计.ResumeLayout(False)
        ResumeLayout(False)
    End Sub

    Friend WithEvents ModernPanel1 As LakeUI.ModernPanel
    Friend WithEvents Panel2 As LakeUI.ModernPanel
    Friend WithEvents Panel1 As LakeUI.ModernPanel
    Friend WithEvents ModernPanel2 As LakeUI.ModernPanel
    Friend WithEvents HCL_视频解码器 As LakeUI.HtmlColorLabel
    Friend WithEvents HCL_视频实时比特率 As LakeUI.HtmlColorLabel
    Friend WithEvents HCL_视频输入帧率和实际渲染 As LakeUI.HtmlColorLabel
    Friend WithEvents HCL_视频输入分辨率和实际渲染 As LakeUI.HtmlColorLabel
    Friend WithEvents HCL_视频输入格式 As LakeUI.HtmlColorLabel
    Friend WithEvents ModernPanel3 As LakeUI.ModernPanel
    Friend WithEvents HCL_音频实时比特率 As LakeUI.HtmlColorLabel
    Friend WithEvents HCL_音频输入格式 As LakeUI.HtmlColorLabel
    Friend WithEvents HCL_音频编码 As LakeUI.HtmlColorLabel
    Friend WithEvents JustEmptyControl1 As LakeUI.JustEmptyControl
    Friend WithEvents 输出音频响度计 As LakeUI.ModernPanel
    Friend WithEvents 输出EPB_BR As LakeUI.ExcellentProgressBar
    Friend WithEvents JustEmptyControl10 As LakeUI.JustEmptyControl
    Friend WithEvents 输出EPB_BL As LakeUI.ExcellentProgressBar
    Friend WithEvents JustEmptyControl9 As LakeUI.JustEmptyControl
    Friend WithEvents 输出EPB_SR As LakeUI.ExcellentProgressBar
    Friend WithEvents JustEmptyControl7 As LakeUI.JustEmptyControl
    Friend WithEvents 输出EPB_SL As LakeUI.ExcellentProgressBar
    Friend WithEvents JustEmptyControl6 As LakeUI.JustEmptyControl
    Friend WithEvents 输出EPB_LFE As LakeUI.ExcellentProgressBar
    Friend WithEvents JustEmptyControl5 As LakeUI.JustEmptyControl
    Friend WithEvents 输出EPB_C As LakeUI.ExcellentProgressBar
    Friend WithEvents JustEmptyControl4 As LakeUI.JustEmptyControl
    Friend WithEvents 输出EPB_R As LakeUI.ExcellentProgressBar
    Friend WithEvents JustEmptyControl3 As LakeUI.JustEmptyControl
    Friend WithEvents 输出EPB_L As LakeUI.ExcellentProgressBar
    Friend WithEvents UltraDetailListView1 As LakeUI.UltraDetailListView
    Friend WithEvents HCL_音频输出格式 As LakeUI.HtmlColorLabel
    Friend WithEvents HCL_视频输出格式 As LakeUI.HtmlColorLabel
    Friend WithEvents 输入音频响度计 As LakeUI.ModernPanel
    Friend WithEvents 输入EPB_BR As LakeUI.ExcellentProgressBar
    Friend WithEvents JustEmptyControl2 As LakeUI.JustEmptyControl
    Friend WithEvents 输入EPB_BL As LakeUI.ExcellentProgressBar
    Friend WithEvents JustEmptyControl8 As LakeUI.JustEmptyControl
    Friend WithEvents EPB_SR输入 As LakeUI.ExcellentProgressBar
    Friend WithEvents JustEmptyControl11 As LakeUI.JustEmptyControl
    Friend WithEvents 输入EPB_SL As LakeUI.ExcellentProgressBar
    Friend WithEvents JustEmptyControl12 As LakeUI.JustEmptyControl
    Friend WithEvents 输入EPB_LFE As LakeUI.ExcellentProgressBar
    Friend WithEvents JustEmptyControl13 As LakeUI.JustEmptyControl
    Friend WithEvents 输入EPB_C As LakeUI.ExcellentProgressBar
    Friend WithEvents JustEmptyControl14 As LakeUI.JustEmptyControl
    Friend WithEvents 输入EPB_R As LakeUI.ExcellentProgressBar
    Friend WithEvents JustEmptyControl15 As LakeUI.JustEmptyControl
    Friend WithEvents 输入EPB_L As LakeUI.ExcellentProgressBar
End Class
