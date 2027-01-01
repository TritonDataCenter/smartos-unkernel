/* Private amd64 ABI of the SmartOS PI. See sys/{spa,dmu,zap,zvol}.h,
 * libzutil.h and libfakekernel/common/taskq.c in illumos-joyent. */
#pragma once
enum { ENOENT = 2, ESRCH = 3, EIO = 5, EEXIST = 17, EINVAL = 22 };
typedef unsigned long u64;
typedef struct nvlist nvlist_t;
typedef struct objset objset_t;
typedef struct dmu_tx dmu_tx_t;

extern void kernel_init(int), kernel_fini(void);
extern nvlist_t *spa_all_configs(u64 *);
extern int spa_get_stats(const char *, nvlist_t **, char *, u64);
extern int spa_open(const char *, void **, void *);
extern void spa_close(void *, void *);
extern int spa_prop_get(void *, nvlist_t **);
extern int nvlist_pack(nvlist_t *, char **, u64 *, int, int);
extern void nvlist_free(nvlist_t *);
extern int spa_create(const char *, nvlist_t *, nvlist_t *, nvlist_t *, void *);
extern int spa_export(char *, nvlist_t **, int, int);
extern int spa_import(const char *, nvlist_t *, nvlist_t *, u64);
extern int zpool_read_label(int, nvlist_t **, int *);
extern int nvlist_alloc(nvlist_t **, unsigned, int);
extern int nvlist_add_string(nvlist_t *, const char *, const char *);
extern int nvlist_add_nvlist_array(nvlist_t *, const char *, nvlist_t **, unsigned);
extern int nvlist_add_nvlist(nvlist_t *, const char *, nvlist_t *);
extern int nvlist_add_uint64(nvlist_t *, const char *, u64);
extern int nvlist_lookup_nvlist(nvlist_t *, const char *, nvlist_t **);
extern int nvlist_lookup_uint64(nvlist_t *, const char *, u64 *);
extern int nvlist_lookup_string(nvlist_t *, const char *, char **);

typedef void create_cb(objset_t *, void *, void *, dmu_tx_t *);
extern int dmu_objset_create(const char *, int, u64, void *, create_cb *, void *);
extern int dmu_objset_type(objset_t *);
typedef struct {
	u64 num_clones, creation_txg, guid;
	int type;
	unsigned char is_snapshot, inconsistent;
	char origin[256];
} dmu_objset_stats_t;
extern void dmu_objset_fast_stat(objset_t *, dmu_objset_stats_t *);
typedef struct {
	unsigned data_block_size, metadata_block_size;
	int type, bonus_type;
	u64 bonus_size;
	unsigned char indirection, checksum, compress, nblkptr, pad[4];
	u64 dnodesize, physical_blocks_512, max_offset, fill_count;
} dmu_object_info_t;
extern int dmu_object_info(objset_t *, u64, dmu_object_info_t *);
extern void dmu_objset_stats(objset_t *, nvlist_t *);
extern int dsl_prop_get_all(objset_t *, nvlist_t **);
extern void dsl_prop_nvlist_add_uint64(nvlist_t *, int, u64);
extern int dmu_objset_clone(const char *, const char *);
extern int dmu_dir_list_next(objset_t *, int, char *, u64 *, u64 *);
extern int dmu_objset_snapshot_one(const char *, const char *);
extern int dmu_objset_hold(const char *, void *, objset_t **);
extern void dmu_objset_rele(objset_t *, void *);
extern int dmu_snapshot_list_next(objset_t *, int, char *, u64 *, u64 *, int *);
extern int zfs_component_namecheck(const char *, int *, char *);
extern int dmu_object_claim(objset_t *, u64, int, int, int, int, dmu_tx_t *);
extern int zap_create_claim(objset_t *, u64, int, int, int, dmu_tx_t *);
extern int zap_update(objset_t *, u64, const char *, int, u64, const void *, dmu_tx_t *);
extern int zap_lookup(objset_t *, u64, const char *, int, u64, void *);
extern int dmu_objset_own(const char *, int, int, int, void *, objset_t **);
extern void dmu_objset_disown(objset_t *, int, void *);
extern dmu_tx_t *dmu_tx_create(objset_t *);
extern void dmu_tx_hold_write(dmu_tx_t *, u64, u64, int);
extern int dmu_tx_assign(dmu_tx_t *, u64);
extern void dmu_tx_commit(dmu_tx_t *), dmu_tx_abort(dmu_tx_t *);
extern void dmu_write(objset_t *, u64, u64, u64, const void *, dmu_tx_t *);
extern int dmu_read(objset_t *, u64, u64, u64, void *, unsigned);
extern void *dmu_objset_pool(objset_t *);
extern void txg_wait_synced(void *, u64);

extern int open(const char *, int, ...), close(int), ioctl(int, int, ...);
extern long read(int, void *, u64), lseek(int, long, int);
extern long write(int, const void *, u64);
extern char *strchr(const char *, int);
extern int strncmp(const char *, const char *, u64);
extern int strcmp(const char *, const char *);
extern u64 strlcat(char *, const char *, u64);
extern u64 strlen(const char *);
extern _Noreturn void _exit(int);
extern void *dlsym(void *, const char *);
extern int _thr_create(void *, u64, void *(*)(void *), void *, long, unsigned *);
