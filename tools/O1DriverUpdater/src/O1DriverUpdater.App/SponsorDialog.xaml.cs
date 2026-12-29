using System.Windows;

namespace O1DriverUpdater.App;

public partial class SponsorDialog : Window
{
    public SponsorDialog()
    {
        InitializeComponent();
    }

    private void Close_Click(object sender, RoutedEventArgs e) => Close();
}
