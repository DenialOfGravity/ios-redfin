/*
 * redfin 1680 (KMV-05): kernel-owned settings replacing /var/local/camera-* and /var/local/venus* flag files.
 * Userland readers (RedwoodAudio.driver, venusd, vtvenus.dylib, vtvenc.dylib) read these sysctls first and treat the
 * legacy flag files only as deprecated transition overrides.
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/sysctl.h>

/* Camera settings (formerly /var/local/camera-*) */
static int sweet_cam_aesettle = 2;
static int sweet_cam_afdone = 1;
static int sweet_cam_antiband = 50;
static int sweet_cam_awb2 = 1;
static int sweet_cam_flashae2 = 1;
static int sweet_cam_ife = 1;
static int sweet_cam_ife_still = 1;
static int sweet_cam_minfps = 24;
static int sweet_cam_noml = 1;
static int sweet_cam_tsfix = 1;
static int sweet_cam_vid_binned = 1;

SYSCTL_INT(_kern, OID_AUTO, sweet_cam_aesettle, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_cam_aesettle, 0,
    "redfin 1680: camera AE settle frames after change (0-8, default 2; replaces camera-aesettle)");
SYSCTL_INT(_kern, OID_AUTO, sweet_cam_afdone, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_cam_afdone, 0,
    "redfin 1680: camera AFOperationCompleted notifications (0/1, default 1; replaces camera-afdone)");
SYSCTL_INT(_kern, OID_AUTO, sweet_cam_antiband, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_cam_antiband, 0,
    "redfin 1680: camera AE anti-banding mains Hz (0/50/60, default 50; replaces camera-antiband)");
SYSCTL_INT(_kern, OID_AUTO, sweet_cam_awb2, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_cam_awb2, 0,
    "redfin 1680: camera AWB brightest-30%% mode (0/1, default 1; replaces camera-awb2)");
SYSCTL_INT(_kern, OID_AUTO, sweet_cam_flashae2, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_cam_flashae2, 0,
    "redfin 1680: camera flash AE longer-exposure/dgain tuning (0/1, default 1; replaces camera-flashae2)");
SYSCTL_INT(_kern, OID_AUTO, sweet_cam_ife, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_cam_ife, 0,
    "redfin 1680: camera IFE NV12 pixel path for moving picture (0/1, default 1; replaces camera-ife)");
SYSCTL_INT(_kern, OID_AUTO, sweet_cam_ife_still, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_cam_ife_still, 0,
    "redfin 1680: camera IFE NV12 pixel path for stills (0/1, default 1; replaces camera-ife-still)");
SYSCTL_INT(_kern, OID_AUTO, sweet_cam_minfps, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_cam_minfps, 0,
    "redfin 1680: camera AE minimum frame rate floor (0 or 5-60, default 24; replaces camera-minfps)");
SYSCTL_INT(_kern, OID_AUTO, sweet_cam_noml, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_cam_noml, 0,
    "redfin 1680: camera graph disable ML/SDOF/Live Photo extras (0/1, default 1; replaces camera-noml)");
SYSCTL_INT(_kern, OID_AUTO, sweet_cam_tsfix, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_cam_tsfix, 0,
    "redfin 1680: capture audio silence-filling disable (0/1, default 1; replaces camera-tsfix)");
SYSCTL_INT(_kern, OID_AUTO, sweet_cam_vid_binned, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_cam_vid_binned, 0,
    "redfin 1680: back camera video formats stream binned mode via IFE (0/1, default 1; replaces camera-vid-binned)");

/* Venus video settings (formerly /var/local/venus* and /var/local/vtvenc-env) */
static int sweet_venus_on = 1;
static int sweet_venus_hwrc = 1;
static int sweet_venus_rpmh_soft = 1;
static int sweet_venus_hevc = 1;

SYSCTL_INT(_kern, OID_AUTO, sweet_venus_on, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_venus_on, 0,
    "redfin 1680: Venus hardware video daemon/VT plug-ins enabled (0/1, default 1; replaces venus.on)");
SYSCTL_INT(_kern, OID_AUTO, sweet_venus_hwrc, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_venus_hwrc, 0,
    "redfin 1680: venusd firmware rate control enabled (0/1, default 1; replaces venusd-hwrc)");
SYSCTL_INT(_kern, OID_AUTO, sweet_venus_rpmh_soft, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_venus_rpmh_soft, 0,
    "redfin 1680: Venus RPMh soft recovery mode (0/1, default 1; replaces venus-rpmh-soft)");
SYSCTL_INT(_kern, OID_AUTO, sweet_venus_hevc, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_venus_hevc, 0,
    "redfin 1680: vtvenc register HEVC hardware encoder (0/1, default 1; replaces vtvenc-env VTVENC_HEVC)");

int sweet_flag_venus_on(void);
int sweet_flag_venus_hwrc(void);
int sweet_flag_venus_rpmh_soft(void);
int sweet_flag_venus_hevc(void);

int sweet_flag_venus_on(void) { return sweet_venus_on; }
int sweet_flag_venus_hwrc(void) { return sweet_venus_hwrc; }
int sweet_flag_venus_rpmh_soft(void) { return sweet_venus_rpmh_soft; }
int sweet_flag_venus_hevc(void) { return sweet_venus_hevc; }
#endif /* ARM64_BOARD_CONFIG_SWEET */
