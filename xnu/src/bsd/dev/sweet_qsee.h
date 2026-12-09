/*
 * KMV-02: In-kernel QSEECOM + Listeners + Keymaster/Gatekeeper + FPC TA transport for redfin (Pixel 5).
 * Shared by sweet_fpcd.c (Touch ID / SweetMesa) and future SYS-07 (SweetKeyStore).
 */
#ifndef _SWEET_QSEE_H_
#define _SWEET_QSEE_H_

#include <stdint.h>
#include <stddef.h>

#define QSEE_APP_NAME_MAX       64
#define QSEE_GK_UID             0x7e000001u
#define QSEE_GK_HANDLE_PATH     "/var/local/tz/gk/handle-7e000001"
#define QSEE_GK_PW_PATH         "/var/local/fpc/gk-test.pw"
#define QSEE_HAT_LEN            69

#define FPC_SENSOR_LEN          0x58
#define FPC_TA_BUSY             (-12)
#define FPC_MAX_FINGERS         5
#define FPC_EARLY_WAKE_MS       60
#define FPC_STORM_IRQS          200

#define QSEE_FPC_DB_LOAD        0xb
#define QSEE_FPC_DB_STORE       0xc

#define QSEE_VFS_FILES          8
#define QSEE_VFS_NAME           96

struct qsee_vfile {
	char name[QSEE_VFS_NAME];
	uint8_t *data;
	uint32_t len, cap;
};

struct qsee_vfs {
	char prefix[96];
	uint32_t max_size;
	struct qsee_vfile f[QSEE_VFS_FILES];
	uint32_t opens, reads, writes, unlinks, refused;
	uint32_t bytes_read, bytes_written;
};

struct qsee_hat_info {
	uint8_t version;
	uint64_t challenge, user_id, authenticator_id, timestamp;
	uint32_t authenticator_type;
};

enum {
	FPC_HAL_GOOD = 0,
	FPC_HAL_CANCEL,
	FPC_HAL_TIMEOUT,
	FPC_HAL_ERR,
	FPC_HAL_FPCERR,
	FPC_HAL_STORM
};

struct fpc_hal_cb {
	void *ctx;
	int slice_ms;
	long cap3_ms;
	long edge_ms;
	int (*stop)(void *ctx);
	void (*finger_up)(void *ctx);   /* cmd 2 (wait_finger_up) + cmd 1 completed: finger is off sensor */
	void (*finger_down)(void *ctx); /* cmd 3 (wait_finger_down) + cmd 4 completed: finger is on sensor */
	void (*retry)(void *ctx, int32_t st4);
	void (*lock)(void *ctx);
	void (*unlock)(void *ctx);
};

/* General QSEECOM API (serialized internally by qsee_lock) */
int sweet_qsee_lookup(const char *name, uint32_t *appid_out);
int sweet_qsee_load_ta(const char *dir, const char *name, uint32_t *appid_out);
int sweet_qsee_unload_ta(uint32_t appid);
int sweet_qsee_check_fpc_appid(uint32_t appid);

/* FPC TA commands (group 10 sensor, group 11 bio, group 3 hw-auth, group 2 db) */
int sweet_qsee_fpc_send64(uint32_t appid, uint8_t *data, size_t len, const char *what);
int sweet_qsee_fpc_sensor_cmd(uint32_t appid, uint8_t *d, uint32_t cmd, int32_t *status);
int sweet_qsee_fpc_bio(uint32_t appid, uint8_t *d, uint32_t cmd, int32_t *status);
int sweet_qsee_fpc_get_ids(uint32_t appid, uint32_t out[5], uint32_t *count, int32_t *status);
int sweet_qsee_fpc_delete(uint32_t appid, uint32_t fid);
int sweet_qsee_fpc_capture_hal(uint32_t appid, long deadline_ms, const struct fpc_hal_cb *cb,
    int32_t *st4, int *rounds);

/* FPC hw-auth (KM 0x205 + GK 0x1002 + FPC g3) */
int sweet_qsee_fpc_authorize_enrol(uint32_t fpc_appid, int32_t *ta_status);
int sweet_qsee_fpc_set_auth_challenge(uint32_t fpc_appid, uint64_t challenge, int32_t *ta_status);
int sweet_qsee_fpc_get_auth_result(uint32_t fpc_appid, uint8_t hat[QSEE_HAT_LEN], int32_t *ta_status);
void sweet_qsee_hat_parse(const uint8_t hat[QSEE_HAT_LEN], struct qsee_hat_info *i);

/* In-memory VFS & FPC template DB load/store */
void sweet_qsee_vfs_init(struct qsee_vfs *v, const char *prefix, uint32_t max_size);
void sweet_qsee_vfs_clear(struct qsee_vfs *v);
struct qsee_vfile *sweet_qsee_vfs_get(struct qsee_vfs *v, const char *name);
int sweet_qsee_vfs_put(struct qsee_vfs *v, const char *name, const uint8_t *d, uint32_t len);
int sweet_qsee_vfs_rename(struct qsee_vfs *v, const char *from, const char *to);
int sweet_qsee_fpc_db_cmd(uint32_t fpc_appid, uint32_t id, const char *path, struct qsee_vfs *v, int32_t *ta_status);

/* Kernel file helper (shared with sweet_fpcd.c) */
int sweet_qsee_read_file(const char *path, uint8_t **buf_out, size_t *len_out, size_t max_len);

/* Stats for diagnostics */
void sweet_qsee_get_stats(uint32_t *smcs, uint32_t *lsnr_served, uint32_t *errors);

#endif /* _SWEET_QSEE_H_ */
