using System.Diagnostics;
using System.Windows;
using O1DriverUpdater.Core;

namespace O1DriverUpdater.App;

public partial class ReleaseNotesDialog : Window
{
    private readonly string _url;

    public ReleaseNotesDialog(ReleaseInfo release)
    {
        InitializeComponent();
        _url = release.HtmlUrl;
        Title = $"发布说明 · {release.TagName}";
        TxtTitle.Text = string.IsNullOrWhiteSpace(release.Name) ? release.TagName : release.Name;
        TxtSubtitle.Text = $"标签：{release.TagName}   |   发布时间：{release.PublishedAt.ToLocalTime():yyyy-MM-dd HH:mm}   |   {(release.IsPrerelease ? "预发布版本" : "正式版")}";
        TxtBody.Text = string.IsNullOrWhiteSpace(release.Body) ? "（该 Release 暂无更新日志）" : release.Body;
        BtnOpenWeb.IsEnabled = !string.IsNullOrWhiteSpace(_url);
    }

    private void OpenWeb_Click(object sender, RoutedEventArgs e)
    {
        if (string.IsNullOrWhiteSpace(_url)) return;
        try { Process.Start(new ProcessStartInfo(_url) { UseShellExecute = true }); } catch { }
    }

    private void Close_Click(object sender, RoutedEventArgs e) => Close();
}
