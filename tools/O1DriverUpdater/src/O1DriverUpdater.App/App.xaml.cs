using System.Windows;
using System.Windows.Media;

namespace O1DriverUpdater.App;

public partial class App : Application
{
    public bool IsDarkTheme { get; private set; }

    public void ApplyTheme(bool dark)
    {
        IsDarkTheme = dark;
        var r = Resources;
        if (dark)
        {
            SetBrush(r, "BgCanvasBrush", "#0F131A");
            SetBrush(r, "CardBgBrush", "#181E29");
            SetBrush(r, "SubCardBgBrush", "#202836");
            SetBrush(r, "BorderBrushSoft", "#2B3548");
            SetBrush(r, "TextPrimaryBrush", "#EFF3FA");
            SetBrush(r, "TextSecondaryBrush", "#9AA7BD");
            SetBrush(r, "AccentBrush", "#2B95FF");
            SetBrush(r, "AccentHoverBrush", "#1882EC");
            SetBrush(r, "AccentSoftBrush", "#19304B");
            SetBrush(r, "SuccessSoftBrush", "#153624");
            SetBrush(r, "WarnSoftBrush", "#3C2B10");
        }
        else
        {
            SetBrush(r, "BgCanvasBrush", "#F3F5F9");
            SetBrush(r, "CardBgBrush", "#FFFFFF");
            SetBrush(r, "SubCardBgBrush", "#F7F9FC");
            SetBrush(r, "BorderBrushSoft", "#E5EAF2");
            SetBrush(r, "TextPrimaryBrush", "#181C25");
            SetBrush(r, "TextSecondaryBrush", "#5F6B7E");
            SetBrush(r, "AccentBrush", "#0D84FF");
            SetBrush(r, "AccentHoverBrush", "#0070E6");
            SetBrush(r, "AccentSoftBrush", "#E8F3FF");
            SetBrush(r, "SuccessSoftBrush", "#E9F9EF");
            SetBrush(r, "WarnSoftBrush", "#FEF3C7");
        }
    }

    private static void SetBrush(ResourceDictionary r, string key, string hex)
    {
        r[key] = new SolidColorBrush((Color)ColorConverter.ConvertFromString(hex));
    }
}
