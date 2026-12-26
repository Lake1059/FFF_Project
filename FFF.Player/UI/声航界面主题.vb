Imports System.Drawing
Imports LakeUI

''' <summary>
''' Shared LakeUI presentation tokens for the soundscape surface. This layer is
''' intentionally visual-only: it does not own audio state, commands or timers.
''' </summary>
Friend NotInheritable Class 声航界面主题
    Private Sub New()
    End Sub

    Friend Shared ReadOnly 背景 As Color = Color.FromArgb(24, 24, 24)
    Friend Shared ReadOnly 表面 As Color = Color.FromArgb(32, 32, 32)
    Friend Shared ReadOnly 表面二 As Color = Color.FromArgb(40, 40, 40)
    Friend Shared ReadOnly 边线 As Color = Color.FromArgb(56, 56, 56)
    Friend Shared ReadOnly 正文 As Color = Color.FromArgb(220, 220, 220)
    Friend Shared ReadOnly 次要 As Color = Color.FromArgb(160, 160, 160)
    Friend Shared ReadOnly 强调 As Color = Color.YellowGreen
    Friend Shared ReadOnly 强调底 As Color = Color.OliveDrab
    Friend Shared ReadOnly 悬停 As Color = Color.FromArgb(40, 220, 220, 220)
    Friend Shared ReadOnly 按下 As Color = Color.FromArgb(80, 220, 220, 220)
    Friend Shared ReadOnly 警告 As Color = Color.SandyBrown
    Friend Shared ReadOnly 危险 As Color = Color.FromArgb(170, 59, 55)
    Friend Shared ReadOnly 正文字体 As New Font("Microsoft YaHei UI", 9.0F)
    Friend Shared ReadOnly 标题字体 As New Font("Microsoft YaHei UI", 10.5F, FontStyle.Bold)
    Friend Shared ReadOnly 页面标题字体 As New Font("Microsoft YaHei UI", 13.5F, FontStyle.Bold)

    Friend Shared Sub StyleLabel(label As HtmlColorLabel, Optional title As Boolean = False)
        label.BackColor = Color.Transparent
        label.ForeColor = If(title, 强调, 正文)
        label.Font = If(title, 标题字体, 正文字体)
        label.TextAlign = HtmlColorLabel.TextAlignEnum.MiddleLeft
    End Sub

    Friend Shared Sub StyleSecondaryLabel(label As HtmlColorLabel)
        StyleLabel(label)
        label.ForeColor = 次要
    End Sub

    Friend Shared Sub StyleButton(button As ModernButton, Optional primary As Boolean = False)
        button.AutoSize = False
        button.BackColor = Color.Transparent
        button.BackColor1 = If(primary, 强调底, 表面)
        button.BorderColor = If(primary, 强调底, 边线)
        button.BorderSize = 0
        button.BorderRadius = 5
        button.ForeColor = If(primary, Color.White, 正文)
        button.HoverBackColor1 = If(primary, 强调, 悬停)
        button.PressedBackColor1 = If(primary, 强调底, 按下)
        button.Font = 正文字体
        button.TabStop = True
    End Sub

    Friend Shared Sub StylePanel(panel As ModernPanel, Optional scroll As Boolean = False)
        panel.BackColor = Color.Transparent
        panel.BackColor1 = 表面
        panel.BorderColor = 边线
        panel.BorderSize = 0
        If scroll Then
            panel.ScrollBarMode = ModernPanel.ScrollMode.Vertical
            panel.ScrollBarTrackColor = Color.FromArgb(18, 220, 220, 220)
            panel.ScrollBarThumbColor = Color.FromArgb(48, 220, 220, 220)
            panel.ScrollBarThumbHoverColor = Color.FromArgb(80, 220, 220, 220)
        End If
    End Sub

    Friend Shared Sub StyleCombo(combo As ModernComboBox)
        combo.BackColor = Color.Transparent
        combo.BackColor1 = 表面
        combo.BorderColor = 边线
        combo.BorderColorFocus = 强调底
        combo.BorderRadius = 5
        combo.BorderSize = 1
        combo.DropDownHoverColor = 悬停
        combo.DropDownSelectedColor = 强调底
        combo.DropDownSelectedForeColor = Color.White
        combo.ForeColor = 正文
        combo.HoverBackColor1 = 悬停
        combo.Padding = New Padding(10, 0, 10, 0)
        combo.SelectionColor = 强调底
    End Sub

    Friend Shared Sub StyleTextBox(box As ModernTextBox, Optional multiline As Boolean = False)
        box.BackColor = Color.Transparent
        box.BackColor1 = 表面
        box.BorderColor = 边线
        box.BorderColorFocus = 强调底
        box.BorderRadius = 5
        box.BorderSize = 1
        box.CaretColor = 正文
        box.ForeColor = 正文
        box.MultiLine = multiline
        box.Padding = If(multiline, New Padding(10, 8, 10, 8), New Padding(10, 0, 10, 0))
        box.SelectionColor = 强调底
    End Sub

    Friend Shared Sub StyleCheckBox(check As ModernCheckBox)
        check.BackColor = Color.Transparent
        check.BoxBorderRadius = 4
        check.BoxBorderSize = 0
        check.BoxCheckedBackColor = 强调底
        check.BoxInnerPadding = 5
        check.BoxSize = 19
        check.BoxUncheckedBackColor = Color.FromArgb(65, 75, 85)
        check.ClickAnywhere = True
        check.ForeColor = 正文
        check.Font = 正文字体
    End Sub

    Friend Shared Sub StyleMenu(menu As ModernContextMenu)
        menu.BackColor = 表面
        menu.BackColor1 = Color.Transparent
        menu.BorderColor = 边线
        menu.BorderSize = 1
        menu.ItemHeight = 30
        menu.HoverBackColor = 悬停
        menu.PressedBackColor = 按下
        menu.MenuForeColor = 正文
        menu.CheckMarkColor = 强调
    End Sub
End Class
