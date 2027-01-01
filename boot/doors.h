#pragma once
struct boot_door {
	unsigned refs, id, event_upcall;
	pid_t owner;
	uint32_t pc, cookie, flags;
	uint32_t params[4];
	char path[MAXPATHLEN];
};
int legacy_registration(uint32_t, uint32_t, uint32_t);
int legacy_post(uint32_t, uint32_t, uint32_t);
struct boot_door *legacy_listener(const char *);
void legacy_events_exit(void);
int boot_events(unsigned, uint32_t);
int begin_event(struct boot_door *, const void *, unsigned);
int enter_server(pid_t);
void leave_server(void);
unsigned door_waiters(void);
struct boot_door *fd_door(unsigned);
struct boot_door *named_door(const char *);
struct stat64_32;
void door_stat(struct boot_door *, struct stat64_32 *);
int boot_close_fd(unsigned);
int new_door_fd(struct boot_door *);
int open_door(struct boot_door *, unsigned);
void boot_door_close(struct boot_door *);
void boot_doors_exit(void);
int detach_door(const char *, unsigned);
int reserve_server(void);
void wake_client(unsigned, int);
