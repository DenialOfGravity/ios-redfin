/*
 * Built-in AMFI interface for SWEET.
 *
 * On Apple platforms AppleMobileFileIntegrity registers this interface and
 * provides entitlements through the closed CoreEntitlements library. SWEET
 * has neither, and code signing reaches it on every exec (ubc_cs_blob_add).
 *
 * Entitlements: when a code signature is added, its XML entitlements blob
 * (already checked against the code directory) is parsed into a
 * SweetEntitlements object (iokit/Kernel/arm/SweetEntitlements.cpp), set as
 * the blob's csb_entitlements, and every query is answered from it. DER-only
 * signatures get none. Code signature and page hash validation stay with the
 * kernel. Trust caches remain unavailable (no Image4), so the TrustCache
 * interface is left at version 0.
 *
 * Platform binaries: AMFI marks binaries whose cdhash is in a trust cache
 * as platform binaries from its vnode_check_signature MAC hook. Without
 * trust caches, the SWEET policy below marks every binary on the root
 * filesystem instead (the iOS system binaries are ad-hoc signed and are
 * platform binaries only through the static trust cache).
 *
 * Interfaces no kernel path uses on SWEET (they serve other Apple kexts)
 * panic with a clear message instead of being NULL.
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <kern/debug.h>
#include <kern/startup.h>
#include <libkern/amfi/amfi.h>
#include <mach/kern_return.h>
#include <sys/codesign.h>
#include <sys/mount.h>
#include <sys/priv.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/ubc_internal.h>
#include <sys/vnode.h>
#include <security/mac_policy.h>

/* iokit/Kernel/arm/SweetEntitlements.cpp */
void *sweet_entitlements_create(const CS_GenericBlob *blob, size_t blob_len);
void *sweet_entitlements_copy_dict(const void *ent);
bool sweet_entitlements_copy_xml(const void *ent, CS_GenericBlob **out);
bool sweet_entitlements_bool(const void *ent, const char *name);
bool sweet_entitlements_string(const void *ent, const char *name, const char *value);
void *sweet_entitlements_copy_object(const void *ent, const char *name);
unsigned int sweet_entitlements_count(const void *ent);
extern void osobject_release(void *object);

/* boot-arg sweet_amfi_debug=1: log the entitlements attached to each signature. */
static TUNABLE(uint32_t, sweet_amfi_debug, "sweet_amfi_debug", 0);

/* The entitlements object of a process's main binary, or NULL. */
static void *
sweet_proc_entitlements(proc_t proc)
{
	struct cs_blob *blob = csproc_get_blob(proc);
	return blob != NULL ? csblob_os_entitlements_get(blob) : NULL;
}

static void
sweet_amfi_entitlements_invalidate(__unused void *os_entitlements)
{
	/* Queries already require a valid signature (csblob_get_entitlements). */
}

static void *
sweet_amfi_entitlements_as_dict(void *os_entitlements)
{
	return sweet_entitlements_copy_dict(os_entitlements);
}

static CEError_t
sweet_amfi_entitlements_query(__unused void *os_entitlements,
    __unused uint8_t cdhash[CS_CDHASH_LEN], __unused CEQuery_t query,
    __unused size_t query_length)
{
	panic("SWEET AMFI: CoreEntitlements queries are not implemented");
}

static bool
sweet_amfi_entitlements_get_transmuted(__unused void *os_entitlements,
    __unused const CS_GenericBlob **blob)
{
	return false;
}

static bool
sweet_amfi_entitlements_get_xml(void *os_entitlements, CS_GenericBlob **blob)
{
	return sweet_entitlements_copy_xml(os_entitlements, blob);
}

static bool
sweet_amfi_get_legacy_profile_exemptions(__unused const uint8_t **profile,
    __unused size_t *profile_length)
{
	return false;
}

static bool
sweet_amfi_get_udid(__unused const uint8_t **udid, __unused size_t *udid_length)
{
	return false;
}

static void *
sweet_amfi_query_context_to_object(__unused CEQueryContext_t ctx)
{
	panic("SWEET AMFI: CoreEntitlements query contexts are not implemented");
}

static kern_return_t
sweet_amfi_adjust_with_monitor(__unused void *os_entitlements,
    __unused const CEQueryContext_t ce_ctx, __unused const void *monitor_sig_obj,
    __unused const char *identity, __unused const uint32_t code_signing_flags)
{
	/* SWEET has no code signing monitor. */
	return KERN_NOT_SUPPORTED;
}

/*
 * Attach the parsed XML entitlements to a code signature being added. This
 * must happen in the vnode_check_signature MAC hook, like AMFI does: later,
 * converting a 4K-page signature to multilevel hashes drops the XML blob.
 * Nothing is granted when the blob is missing, unreadable or does not match
 * its code directory hash.
 */
static void
sweet_amfi_attach_entitlements(struct cs_blob *code_signing_blob)
{
	void *xml = NULL;
	size_t xml_len = 0;

	if (csblob_get_entitlements(code_signing_blob, &xml, &xml_len) != 0) {
		printf("SWEET AMFI: %s: entitlements do not match the code directory, granting none\n",
		    csblob_get_identity(code_signing_blob));
		return;
	}
	if (xml == NULL) {
		return;                 /* no XML entitlements */
	}
	void *ent = sweet_entitlements_create(xml, xml_len);
	if (ent == NULL) {
		printf("SWEET AMFI: %s: unreadable entitlements (%zu bytes), granting none\n",
		    csblob_get_identity(code_signing_blob), xml_len);
		return;
	}
	if (sweet_amfi_debug) {
		/* The test keys only exist in tools/mkinit.py test signatures. */
		printf("SWEET AMFI: %s: %u entitlements (test: bool %d string %d array %d)\n",
		    csblob_get_identity(code_signing_blob), sweet_entitlements_count(ent),
		    sweet_entitlements_bool(ent, "com.apple.private.sweet.test-bool"),
		    sweet_entitlements_string(ent, "com.apple.private.sweet.test-string", "hello"),
		    sweet_entitlements_string(ent, "com.apple.private.sweet.test-array", "two"));
	}
	csblob_os_entitlements_set(code_signing_blob, ent);    /* takes a reference */
	osobject_release(ent);
}

static kern_return_t
sweet_amfi_adjust_without_monitor(__unused void *os_entitlements,
    __unused struct cs_blob *code_signing_blob)
{
	/* Entitlements were attached in sweet_amfi_vnode_check_signature. */
	return KERN_SUCCESS;
}

static kern_return_t
sweet_amfi_query_boolean(const void *os_entitlements, const char *entitlement_name)
{
	return sweet_entitlements_bool(os_entitlements, entitlement_name) ? KERN_SUCCESS : KERN_DENIED;
}

static kern_return_t
sweet_amfi_query_boolean_with_proc(const proc_t proc, const char *entitlement_name)
{
	return sweet_amfi_query_boolean(sweet_proc_entitlements(proc), entitlement_name);
}

static kern_return_t
sweet_amfi_query_string(const void *os_entitlements,
    const char *entitlement_name, const char *entitlement_value)
{
	return sweet_entitlements_string(os_entitlements, entitlement_name, entitlement_value) ?
	       KERN_SUCCESS : KERN_DENIED;
}

static kern_return_t
sweet_amfi_query_string_with_proc(const proc_t proc,
    const char *entitlement_name, const char *entitlement_value)
{
	return sweet_amfi_query_string(sweet_proc_entitlements(proc), entitlement_name,
	           entitlement_value);
}

static kern_return_t
sweet_amfi_copy_object(const void *os_entitlements,
    const char *entitlement_name, void **entitlement_object)
{
	void *obj = sweet_entitlements_copy_object(os_entitlements, entitlement_name);
	if (entitlement_object) {
		*entitlement_object = obj;
	} else if (obj) {
		osobject_release(obj);
	}
	return obj ? KERN_SUCCESS : KERN_NOT_FOUND;
}

static kern_return_t
sweet_amfi_copy_object_with_proc(const proc_t proc,
    const char *entitlement_name, void **entitlement_object)
{
	return sweet_amfi_copy_object(sweet_proc_entitlements(proc), entitlement_name,
	           entitlement_object);
}

static const amfi_t sweet_amfi = {
	.OSEntitlements_invalidate = sweet_amfi_entitlements_invalidate,
	.OSEntitlements_asdict = sweet_amfi_entitlements_as_dict,
	.OSEntitlements_query = sweet_amfi_entitlements_query,
	.OSEntitlements_get_transmuted = sweet_amfi_entitlements_get_transmuted,
	.OSEntitlements_get_xml = sweet_amfi_entitlements_get_xml,
	/* CoreEntitlements is only used by the PMAP_CS code signing monitor. */
	.get_legacy_profile_exemptions = sweet_amfi_get_legacy_profile_exemptions,
	.get_udid = sweet_amfi_get_udid,
	.query_context_to_object = sweet_amfi_query_context_to_object,
	/* .TrustCache stays version 0: trust caches are unavailable without Image4. */
	.OSEntitlements = {
		.version = OSENTITLEMENTS_INTERFACE_VERSION,
		.adjustContextWithMonitor = sweet_amfi_adjust_with_monitor,
		.adjustContextWithoutMonitor = sweet_amfi_adjust_without_monitor,
		.queryEntitlementBoolean = sweet_amfi_query_boolean,
		.queryEntitlementBooleanWithProc = sweet_amfi_query_boolean_with_proc,
		.queryEntitlementString = sweet_amfi_query_string,
		.queryEntitlementStringWithProc = sweet_amfi_query_string_with_proc,
		.copyEntitlementAsOSObject = sweet_amfi_copy_object,
		.copyEntitlementAsOSObjectWithProc = sweet_amfi_copy_object_with_proc,
	},
};

__startup_func
static void
sweet_amfi_register(void)
{
	amfi_interface_register(&sweet_amfi);
	printf("SWEET AMFI: built-in interface registered (XML entitlements)\n");
}
STARTUP(EARLY_BOOT, STARTUP_RANK_MIDDLE, sweet_amfi_register);

/*
 * The signature reached this hook validated, so mark it CS_SIGNED like AMFI
 * does: exec copies the flag to the process, and csproc_get_blob() (csops
 * status, cdhash, platform and entitlement queries by process) ignores
 * processes without it. Every signed binary on the root filesystem is a
 * platform binary. New signatures (ubc_cs_blob_add passes its writable copy;
 * revalidation passes the read-only blob itself) get their entitlements here.
 */
static int
sweet_amfi_vnode_check_signature(struct vnode *vp, __unused struct label *label,
    __unused cpu_type_t cpu_type, struct cs_blob *cs_blob,
    unsigned int *cs_flags, __unused unsigned int *signer_type,
    __unused int flags, __unused unsigned int platform,
    __unused char **fatal_failure_desc, __unused size_t *fatal_failure_desc_len)
{
	mount_t mp = vnode_mount(vp);
	*cs_flags |= CS_SIGNED;
	if (mp != NULL && (vfs_flags(mp) & MNT_ROOTFS)) {
		*cs_flags |= CS_PLATFORM_BINARY;
	}
	if (cs_blob != cs_blob->csb_ro_addr && cs_blob->csb_entitlements == NULL) {
		sweet_amfi_attach_entitlements(cs_blob);
	}
	return 0;
}

/*
 * Policy "Sandbox": libsystem_sandbox calls __mac_syscall("Sandbox", op,
 * arg). Without a policy of that name every call fails with ENOPOLICY and
 * launchd reports mach lookups as "error = 159: Sandbox restriction"
 * (backboardd cannot reach mobilegestalt or iohideventsystem; tccd:
 * "profile not found"). SWEET runs without a sandbox: operations succeed
 * (checks allow, profile init is accepted); container paths come from
 * the process's CFFIXED_USER_HOME (ENOENT if it has none), extensions are
 * issued and consumed (below). The first use of each operation number is
 * logged.
 */
static uint64_t sweet_sandbox_seen;
static TUNABLE(uint32_t, sweet_sandbox_check_null, "sweetsandboxcheck", 1);

/* op 4: bsd/kern/redfin_sandbox_container.c (CFFIXED_USER_HOME of the process; ENOENT if none or sweetcontainer=0) */
int sweet_sandbox_container_path(user_addr_t arg);

/*
 * op 2 (_sandbox_check_common in libsystem_sandbox.dylib):
 *   { u64 out_ptr, s64 pid, u64 operation, u64 filter_type, u64 filter_arg, u64 flags }
 * Non-NULL operation checks remain allowed (*out_ptr = 0). When operation == NULL
 * (sandbox_check(pid, NULL, SANDBOX_FILTER_NONE) -- "is target process sandboxed?"),
 * processes holding the "seatbelt-profiles" entitlement (e.g. MessagesBlastDoorService,
 * which otherwise asserts "BlastDoor cannot run unsandboxed." and aborts every
 * incoming SMS/iMessage unpack) get *out_ptr = 1.
 */
static int
sweet_sandbox_check_null_op(struct proc *p, user_addr_t arg)
{
	uint64_t a[6];

	if (!sweet_sandbox_check_null || arg == 0) {
		return 0;
	}
	if (copyin(arg, a, sizeof(a)) != 0) {
		return 0;
	}
	if (a[2] != 0 || a[0] == 0) {
		return 0;
	}
	if ((a[5] & 0x80000000ULL) != 0 || a[1] == 0 || a[1] > 0x7fffffffULL) {
		return 0;
	}
	int pid = (int)a[1];
	bool self = (pid == proc_pid(p));
	proc_t target = self ? p : proc_find(pid);
	if (target == NULL) {
		return 0;
	}
	int sandboxed = 0;
	void *ent = sweet_proc_entitlements(target);
	if (ent != NULL) {
		void *obj = sweet_entitlements_copy_object(ent, "seatbelt-profiles");
		if (obj != NULL) {
			osobject_release(obj);
			sandboxed = 1;
		}
	}
	if (!self) {
		proc_rele(target);
	}
	if (sandboxed) {
		uint64_t res = 1;
		if (copyout(&res, (user_addr_t)a[0], sizeof(res)) == 0) {
			static uint32_t logged;
			if (logged < 32) {
				logged++;
				char cname[32];
				proc_name(proc_pid(p), cname, sizeof(cname));
				printf("SWEET Sandbox: %s op 2 (NULL) pid %d -> sandboxed=1\n",
				    cname, pid);
			}
		}
	}
	return 0;
}

/*
 * Extension tokens. tccd hands the processes it allows a sandbox extension
 * for the service (sandbox_extension_issue_generic("com.apple.tcc.kTCCServiceCamera")
 * and the like), and takes a failure to issue one for a refusal: Camera.app
 * was told "Failed to issue Sandbox Extension for kTCCServiceCamera", its
 * AVCaptureDeviceInput failed with -11852 "Cannot use Back Camera" and the
 * preview stayed black. With no sandbox an extension is nothing to enforce:
 * issuing one writes a token of our own into the caller's buffer, and
 * consuming one gives handle 1 (release and the rest are allowed).
 *
 * libsystem_sandbox (iOS 16), issue (op 5): { u64 class, u64 type, u64 path,
 * u64 flags, u64 token buffer (malloc 2048, not cleared), u64 pid,
 * u64 pid version } -- the buffer is returned as the token when the call
 * succeeds. Consume (op 6): { u64 token, u64 length + 1, u64 handle out }.
 */
#define SWEET_SANDBOX_TOKEN "0000000000000000000000000000000000000000;00;00000000;00000000;sweet"

static int
sweet_sandbox_issue(user_addr_t arg)
{
	uint64_t a[7];
	int error = copyin(arg, a, sizeof(a));

	if (error == 0) {
		error = copyout(SWEET_SANDBOX_TOKEN, (user_addr_t)a[4], sizeof(SWEET_SANDBOX_TOKEN));
	}
	return error;
}

static int
sweet_sandbox_consume(user_addr_t arg)
{
	uint64_t a[3], handle = 1;
	int error = copyin(arg, a, sizeof(a));

	if (error == 0 && a[2] != 0) {
		error = copyout(&handle, (user_addr_t)a[2], sizeof(handle));
	}
	return error;
}

static int
sweet_sandbox_syscall(struct proc *p, int call, user_addr_t arg)
{
	if (call >= 0 && call < 64 && !(sweet_sandbox_seen & (1ULL << call))) {
		sweet_sandbox_seen |= 1ULL << call;
		char name[32];
		proc_name(proc_pid(p), name, sizeof(name));
		printf("SWEET Sandbox: %s op %d\n", name, call);
	}
	switch (call) {
	case 2:         /* sandbox_check */
		return sweet_sandbox_check_null_op(p, arg);
	case 5:         /* extension issue */
		return sweet_sandbox_issue(arg);
	case 6:         /* extension consume */
		return sweet_sandbox_consume(arg);
	case 4:         /* container path (audit token / pid) */
		return sweet_sandbox_container_path(arg);
	case 0x43:      /* container expected */
		return ENOENT;
	default:
		return 0;
	}
}

/*
 * Policy "AMFI" syscalls. dyld asks amfi_check_dyld_policy_self (call 0x5a,
 * arg = { u64 input flags, user pointer to u64 output flags }) what the
 * process may do; on error it gets 0 = nothing, and with nothing every
 * @rpath/@executable_path/@loader_path load fails ("security policy does not
 * allow @ path expansion"): any app with embedded frameworks. Grant @ paths
 * always, and DYLD_* variables, fallback paths, interposing, failed
 * insertions and LC_DYLD_ENVIRONMENT unless the process is restricted
 * (__RESTRICT segment) or FairPlay encrypted, like a development device.
 * Other calls fail with ENOPOLICY as before the policy had this name.
 */
#define SWEET_AMFI_DYLD_POLICY_SELF     0x5a
#define SWEET_AMFI_DYLD_IN_RESTRICTED   (1ULL << 1)
#define SWEET_AMFI_DYLD_IN_ENCRYPTED    (1ULL << 2)
#define SWEET_AMFI_DYLD_AT_PATH         (1ULL << 0)
#define SWEET_AMFI_DYLD_DEVELOPMENT     0xfaULL         /* path vars, fallback, print, insert failures, interpose, embedded vars */

/*
 * Policy "AMFI" call 0x60 (96) = amfi_interface_query_bootarg_state(&out_u64)
 * in libmis: __mac_syscall("AMFI", 0x60, &out). installd/lsd ask this to decide
 * -[MIDaemonConfiguration codeSigningEnforcementIsDisabled]; before the policy
 * answered it they got ENOPOLICY ("Policy not found") -> enforcement treated as
 * ON -> installd's MICodeSigningVerifier rejects ad-hoc-signed apps as unsigned
 * (0xe800801c). This kernel does not enforce code signing (every cdhash is
 * trusted, CS_SIGNED is set unconditionally), so report enforcement disabled.
 * Bit 0 of the returned state is "cs_enforcement_disable". The exact mask is
 * tunable live via kern.sweet_amfi_bootarg_state so it can be adjusted without a
 * reboot if a consumer checks a different bit (installd caches the answer with
 * dispatch_once, so restart it after changing this).
 */
#define SWEET_AMFI_QUERY_BOOTARG_STATE  0x60
/*
 * Bit 0 (0x1): cs_enforcement_disable (installd MIDaemonConfiguration).
 * Bit 1 (0x2): amfi_get_out_of_my_way / allow ad-hoc signing (FrontBoardServices
 * FBSSignatureValidationService checks state & 0x82 to set __AdHocSupported,
 * allowing SpringBoard to launch ad-hoc-signed User apps from /var/containers).
 */
int sweet_amfi_bootarg_state = 0x3;
SYSCTL_INT(_kern, OID_AUTO, sweet_amfi_bootarg_state,
    CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_amfi_bootarg_state, 0,
    "AMFI bootarg-state bitmask returned to amfi_interface_query_bootarg_state");

static uint64_t sweet_amfi_seen[2];

static int
sweet_amfi_syscall(struct proc *p, int call, user_addr_t arg)
{
	if (call >= 0 && call < 128 && !(sweet_amfi_seen[call / 64] & (1ULL << (call % 64)))) {
		sweet_amfi_seen[call / 64] |= 1ULL << (call % 64);
		char name[32];
		proc_name(proc_pid(p), name, sizeof(name));
		printf("SWEET AMFI: %s syscall %d\n", name, call);
	}
	if (call == SWEET_AMFI_QUERY_BOOTARG_STATE) {
		uint64_t state = (uint64_t)(uint32_t)sweet_amfi_bootarg_state;
		return copyout(&state, arg, sizeof(state));
	}
	if (call != SWEET_AMFI_DYLD_POLICY_SELF) {
		return ENOPOLICY;
	}
	struct {
		uint64_t input;
		uint64_t output;        /* user pointer */
	} args;
	int error = copyin(arg, &args, sizeof(args));
	if (error) {
		return error;
	}
	uint64_t out = SWEET_AMFI_DYLD_AT_PATH;
	if (!(args.input & (SWEET_AMFI_DYLD_IN_RESTRICTED | SWEET_AMFI_DYLD_IN_ENCRYPTED))) {
		out |= SWEET_AMFI_DYLD_DEVELOPMENT;
	}
	return copyout(&out, (user_addr_t)args.output, sizeof(out));
}

static const struct mac_policy_ops sweet_amfi_mac_ops = {
	.mpo_vnode_check_signature = sweet_amfi_vnode_check_signature,
	.mpo_policy_syscall = sweet_amfi_syscall,
};

/*
 * Privileges for non-root processes come from MAC policies (priv_check_cred
 * -> mac_priv_grant); on iOS Sandbox/AMFI grant them. Without a grant UIKit
 * apps die in CoreAnimation setup: work_interval_create(CA_CLIENT) needs
 * PRIV_WORK_INTERVAL ("Failed to create work interval", SpringBoard).
 * Grant that one; log the first denial of each other privilege per process.
 *
 * 0913: network privileges, which the iOS Sandbox grants from entitlements. Without
 * PRIV_NET_PRIVILEGED_SOCKET_DELEGATE, the daemons that open connections for apps
 * (com.apple.WebKit.Networking, nsurlsessiond, trustd, mDNSResponder, cloudd, geod) had
 * every attributed NECP client refused (necp_client_add: EPERM), so Safari, the App
 * Store and certificate checks stalled or failed. Granted to the kernel and platform
 * binaries, or to a process holding the matching entitlement.
 */
static const struct {
	int priv;
	const char *entitlement;
} sweet_priv_entitled[] = {
	{ PRIV_NET_PRIVILEGED_TRAFFIC_CLASS, "com.apple.private.network.traffic-class" },
	{ PRIV_NET_PRIVILEGED_SOCKET_DELEGATE, "com.apple.private.network.socket-delegate" },
	{ PRIV_NET_INTERFACE_CONTROL, "com.apple.private.network.interface-control" },
	{ PRIV_NET_PRIVILEGED_NETWORK_STATISTICS, "com.apple.private.network.statistics" },
	{ PRIV_NET_PRIVILEGED_NECP_POLICIES, "com.apple.private.necp.policies" },
	{ PRIV_NET_PRIVILEGED_NECP_MATCH, "com.apple.private.necp.match" },
	{ PRIV_NET_QOSMARKING_POLICY_OVERRIDE, "com.apple.private.network.qosmarking-policy-override" },
	{ PRIV_NET_RESTRICTED_ROUTE_NC_READ, "com.apple.private.network.route-nc-read" },
	{ PRIV_NET_VALIDATED_RESOLVER, "com.apple.private.network.validated-resolver" },
	{ PRIV_GLOBAL_PROC_INFO, "com.apple.private.kernel.global-proc-info" },
	/* 1016: Skywalk nexus privileges. bluetoothd registers a user-pipe nexus for A2DP audio
	   (AudioSkywalkPipe); denied, os_channel_create_extended returned NULL and bluetoothd crashed
	   in os_channel_get_fd(NULL) the moment headphones started streaming. */
	{ PRIV_SKYWALK_REGISTER_USER_PIPE, "com.apple.private.skywalk.register-user-pipe" },
	{ PRIV_SKYWALK_REGISTER_KERNEL_PIPE, "com.apple.private.skywalk.register-kernel-pipe" },
	{ PRIV_SKYWALK_LOW_LATENCY_CHANNEL, "com.apple.private.skywalk.low-latency-channel" },
};

static bool
sweet_priv_entitled_grant(int priv)
{
	for (size_t i = 0; i < sizeof(sweet_priv_entitled) / sizeof(sweet_priv_entitled[0]); i++) {
		if (sweet_priv_entitled[i].priv != priv) {
			continue;
		}
		proc_t p = current_proc();
		if (p == kernproc || csproc_get_platform_binary(p)) {
			return true;
		}
		void *ent = sweet_proc_entitlements(p);
		return ent != NULL && sweet_entitlements_bool(ent, sweet_priv_entitled[i].entitlement);
	}
	return false;
}
#define SWEET_PRIV_LOG_MAX      64
static struct {
	int  priv;
	char name[20];
} sweet_priv_logged[SWEET_PRIV_LOG_MAX];
static int sweet_priv_logged_count;

static int
sweet_sandbox_priv_grant(kauth_cred_t cred __unused, int priv)
{
	if (priv == PRIV_WORK_INTERVAL || sweet_priv_entitled_grant(priv)) {
		return 0;
	}
	char name[20];
	proc_selfname(name, sizeof(name));
	for (int i = 0; i < sweet_priv_logged_count; i++) {
		if (sweet_priv_logged[i].priv == priv &&
		    strncmp(sweet_priv_logged[i].name, name, sizeof(name)) == 0) {
			return EPERM;
		}
	}
	if (sweet_priv_logged_count < SWEET_PRIV_LOG_MAX) {
		sweet_priv_logged[sweet_priv_logged_count].priv = priv;
		strlcpy(sweet_priv_logged[sweet_priv_logged_count].name, name, sizeof(name));
		sweet_priv_logged_count++;
		printf("SWEET Sandbox: %s privilege %d denied\n", name, priv);
	}
	return EPERM;
}

static const struct mac_policy_ops sweet_sandbox_mac_ops = {
	.mpo_policy_syscall = sweet_sandbox_syscall,
	.mpo_priv_grant = sweet_sandbox_priv_grant,
};

static struct mac_policy_conf sweet_sandbox_mac_conf = {
	.mpc_name = "Sandbox",
	.mpc_fullname = "SWEET permissive sandbox stand-in",
	.mpc_ops = &sweet_sandbox_mac_ops,
};

static mac_policy_handle_t sweet_sandbox_mac_handle;

static struct mac_policy_conf sweet_amfi_mac_conf = {
	.mpc_name = "AMFI",     /* __mac_syscall("AMFI", ...) finds it by this name */
	.mpc_fullname = "SWEET built-in Mobile File Integrity",
	.mpc_ops = &sweet_amfi_mac_ops,
};

static mac_policy_handle_t sweet_amfi_mac_handle;

/* Called from bsd_init once MAC policies can register, before any exec. */
void sweet_amfi_policy_register(void);

void
sweet_amfi_policy_register(void)
{
	int error = mac_policy_register(&sweet_amfi_mac_conf, &sweet_amfi_mac_handle, NULL);
	printf("SWEET AMFI: platform binary policy %s (%d)\n",
	    error ? "NOT registered" : "registered", error);
	error = mac_policy_register(&sweet_sandbox_mac_conf, &sweet_sandbox_mac_handle, NULL);
	printf("SWEET Sandbox: permissive policy %s (%d)\n",
	    error ? "NOT registered" : "registered", error);
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
