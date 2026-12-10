package dev.idroid.panel;

/** Request freshness regression; needs android.jar on the host classpath for type resolution. */
public final class CameraBridgeRequestTest {
    private static void check(boolean condition, String message) {
        if (!condition) throw new AssertionError(message);
    }
    public static void main(String[] args) {
        long start = 10_000_000_000L, now = 12_000_000_000L;
        check(CameraBridge.freshRequest("IDCAM1 11000000000 123 1", start, now), "fresh active request");
        check(!CameraBridge.freshRequest("IDCAM1 9999999999 123 1", start, now), "prior foreground ignored");
        check(!CameraBridge.freshRequest("IDCAM1 13000000000 123 1", start, now), "future ignored");
        check(!CameraBridge.freshRequest("IDCAM1 11000000000 123 1", start, 17_000_000_000L), "stale ignored");
        check(!CameraBridge.freshRequest("IDCAM1 11000000000 0 1", start, now), "invalid pid");
        check(!CameraBridge.freshRequest("IDCAM1 11000000000 123 0", start, now), "invalid serial");
        check(!CameraBridge.freshRequest("IDCAM1 999999999999999999999 123 1", start, now), "overflow ignored");
        check(!CameraBridge.freshRequest("IDCAM1 11000000000 123 1 extra", start, now), "extra fields ignored");
        check(!CameraBridge.freshRequest("IDCAM2 11000000000 123 1", start, now), "unknown protocol ignored");
        check(!CameraBridge.freshRequest("", start, now), "empty ignored");
        System.out.println("CameraBridge requests: all checks passed");
    }
}
