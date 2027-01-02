Imports System.Runtime.InteropServices

''' <summary>
''' 任务栏缩略图底部按钮：上一个、播放/暂停、下一个。
''' 图标直接取自播放器现有的按钮资源，缩小成任务栏工具栏要求的 16×16 HICON；
''' 点击动作全部转交 Form1 的既有播放入口，不在这里维护第二份播放状态。
''' </summary>
Friend NotInheritable Class 播放器任务栏缩略图
    Implements IDisposable

    Private Const 任务栏图标尺寸 As Integer = 16
    Private Const 上一个按钮索引 As Integer = 0
    Private Const 播放暂停按钮索引 As Integer = 1
    Private Const 下一个按钮索引 As Integer = 2

    Private Shared ReadOnly 需要图标 As 播放器按钮图标() = {
        播放器按钮图标.倒退或上一个,
        播放器按钮图标.播放,
        播放器按钮图标.暂停,
        播放器按钮图标.前进或下一个
    }

    <DllImport("user32.dll", SetLastError:=True)>
    Private Shared Function DestroyIcon(hIcon As IntPtr) As <MarshalAs(UnmanagedType.Bool)> Boolean
    End Function

    Private ReadOnly 工具栏 As New LakeUI.TaskbarThumbnailToolbar()
    Private ReadOnly 图标表 As New Dictionary(Of 播放器按钮图标, Icon)()
    Private 当前播放中 As Boolean
    Private 已释放 As Boolean

    Friend Sub New(所有者 As Form, 图标资源 As 播放器按钮图标资源,
                   播放暂停 As Action, 上一个 As Action, 下一个 As Action)
        ArgumentNullException.ThrowIfNull(所有者)
        ArgumentNullException.ThrowIfNull(图标资源)
        ArgumentNullException.ThrowIfNull(播放暂停)
        ArgumentNullException.ThrowIfNull(上一个)
        ArgumentNullException.ThrowIfNull(下一个)

        Try
            For Each 图标类型 In 需要图标
                图标表.Add(图标类型, 创建任务栏图标(图标资源.取得(图标类型)))
            Next

            工具栏.Buttons.Add(New LakeUI.ThumbnailToolbarButton(图标表(播放器按钮图标.倒退或上一个), "上一个"))
            工具栏.Buttons.Add(New LakeUI.ThumbnailToolbarButton(图标表(播放器按钮图标.播放), "播放"))
            工具栏.Buttons.Add(New LakeUI.ThumbnailToolbarButton(图标表(播放器按钮图标.前进或下一个), "下一个"))
            AddHandler 工具栏.Buttons(上一个按钮索引).Click, Sub(sender, e) 上一个()
            AddHandler 工具栏.Buttons(播放暂停按钮索引).Click, Sub(sender, e) 播放暂停()
            AddHandler 工具栏.Buttons(下一个按钮索引).Click, Sub(sender, e) 下一个()
            工具栏.Attach(所有者)
        Catch
            工具栏.Dispose()
            释放图标()
            Throw
        End Try
    End Sub

    ''' <summary>按当前播放状态更新中间按钮的图标与提示文本。</summary>
    Friend Sub 更新播放状态(状态 As 播放状态)
        If 已释放 Then Return
        Dim 播放中 As Boolean = (状态 = 播放状态.正在播放)
        If 播放中 = 当前播放中 Then Return
        当前播放中 = 播放中
        Dim 按钮 = 工具栏.Buttons(播放暂停按钮索引)
        按钮.ButtonIcon = If(播放中, 图标表(播放器按钮图标.暂停), 图标表(播放器按钮图标.播放))
        按钮.Tooltip = If(播放中, "暂停", "播放")
        工具栏.UpdateButtons()
    End Sub

    ''' <summary>把播放器现有的 48×48 透明 PNG 缩小为任务栏工具栏要求的 16×16 图标。</summary>
    Friend Shared Function 创建任务栏图标(源图像 As Image) As Icon
        ArgumentNullException.ThrowIfNull(源图像)
        Using 画布 As New Bitmap(任务栏图标尺寸, 任务栏图标尺寸, Imaging.PixelFormat.Format32bppArgb)
            Using 图形 = Graphics.FromImage(画布)
                图形.Clear(Color.Transparent)
                图形.CompositingMode = Drawing2D.CompositingMode.SourceOver
                图形.InterpolationMode = Drawing2D.InterpolationMode.HighQualityBicubic
                图形.PixelOffsetMode = Drawing2D.PixelOffsetMode.HighQuality
                图形.SmoothingMode = Drawing2D.SmoothingMode.AntiAlias
                图形.DrawImage(源图像, New Rectangle(0, 0, 任务栏图标尺寸, 任务栏图标尺寸),
                    0, 0, 源图像.Width, 源图像.Height, GraphicsUnit.Pixel)
            End Using
            Dim hIcon = 画布.GetHicon()
            Try
                Using 临时图标 = Icon.FromHandle(hIcon)
                    Return DirectCast(临时图标.Clone(), Icon)
                End Using
            Finally
                DestroyIcon(hIcon)
            End Try
        End Using
    End Function

    Private Sub 释放图标()
        For Each 当前图标 In 图标表.Values
            当前图标.Dispose()
        Next
        图标表.Clear()
    End Sub

    Public Sub Dispose() Implements IDisposable.Dispose
        If 已释放 Then Return
        已释放 = True
        Try
            工具栏.Detach()
        Catch
        End Try
        工具栏.Dispose()
        释放图标()
    End Sub
End Class
