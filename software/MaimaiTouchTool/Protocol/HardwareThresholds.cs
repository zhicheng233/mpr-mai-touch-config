namespace MaimaiTouchTool.Protocol;

/// <summary>MPR121 register thresholds for a software touch delta in filtered-count units.</summary>
public static class HardwareThresholds
{
    public const int Scale = 4;
    public const int Hysteresis = 4;

    public static (int Touch, int Release) FromSoftwareDelta(int delta)
    {
        delta = Math.Clamp(delta, 1, 1020);
        var touch = Math.Max(2, (delta + Scale - 1) / Scale);
        var releaseCounts = Math.Max(0, delta - Hysteresis);
        var release = Math.Clamp((releaseCounts + Scale - 1) / Scale, 1, touch - 1);
        return (touch, release);
    }
}
