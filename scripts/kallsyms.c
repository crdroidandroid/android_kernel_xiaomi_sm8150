/* Generate assembler source containing symbol information
 *
 * Copyright 2002       by Kai Germaschewski
 *
 * This software may be used and distributed according to the terms
 * of the GNU General Public License, incorporated herein by reference.
 *
 * Usage: kallsyms [--all-symbols] [--absolute-percpu]  in.map > out.S
 *
 *      Table compression uses all the unused char codes on the symbols and
 *  maps these to the most used substrings (tokens). For instance, it might
 *  map char code 0xF7 to represent "write_" and then in every symbol where
 *  "write_" appears it can be replaced by 0xF7, saving 5 bytes.
 *      The used codes themselves are also placed in the table so that the
 *  decompresion can work without "special cases".
 *      Applied to kernel symbols, this usually produces a compression ratio
 *  of about 50%.
 *
 */

#include <errno.h>
#include <getopt.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <limits.h>

#include <xalloc.h>

#define ARRAY_SIZE(arr) (sizeof(arr) / sizeof(arr[0]))

#define KSYM_NAME_LEN		512

struct sym_entry {
	unsigned long long addr;
	unsigned int len;
	unsigned int seq;
	bool percpu_absolute;
	unsigned char sym[];
};

struct addr_range {
	const char *start_sym, *end_sym;
	unsigned long long start, end;
};

static unsigned long long _text;
static unsigned long long relative_base;
static struct addr_range text_ranges[] = {
	{ "_stext",     "_etext"     },
	{ "_sinittext", "_einittext" },
};
#define text_range_text     (&text_ranges[0])
#define text_range_inittext (&text_ranges[1])

static struct addr_range percpu_range = {
	"__per_cpu_start", "__per_cpu_end", -1ULL, 0
};

static struct sym_entry **table;
static unsigned int table_size, table_cnt;
static int all_symbols;
static int absolute_percpu;

static int token_profit[0x10000];

/* the table that holds the result of the compression */
static unsigned char best_table[256][2];
static unsigned char best_table_len[256];

static int ksu_susfs_symbol_hide;

static void usage(void)
{
	fprintf(stderr, "Usage: kallsyms [--all-symbols] [--absolute-percpu] [--ksu-susfs-symbol-hide] in.map > out.S\n");
	exit(1);
}

static char *sym_name(const struct sym_entry *s)
{
	return (char *)s->sym + 1;
}

static bool is_ignored_symbol(const char *name, char type)
{

	/* Prefixes only KernelSU and SUSFS symbols use. */
	static const char * const ksu_susfs_name_prefixes[] = {
		"ksu_",
		"__ksu_",
		"susfs_",
		"__susfs_",
		"ksud",
		"ksuver",
		"kernelsu",
		"__initcall__kmod_kernelsu__",
		"__initstub__kmod_kernelsu__",
		"__kcfi_typeid_ksu_",
		"__kcfi_typeid_susfs_",
		NULL
	};

	/* KernelSU / susfs symbols, will be removed in compile time when the feature is enabled. */
	static const char * const ksu_susfs_prefixes[] = {
		"__initcall__kmod_kernelsu__355_187_kernelsu_init6",
		"__kcfi_typeid_allowed_for_su",
		"__kcfi_typeid_always_allow",
		"__kcfi_typeid_apply_kernelsu_rules",
		"__kcfi_typeid_delayed_work_timer_fn",
		"__kcfi_typeid_escape_to_root_for_adb_root",
		"__kcfi_typeid_getenforce",
		"__kcfi_typeid_is_ksu_domain",
		"__kcfi_typeid_ksu_init_symbol_resolver",
		"__kcfi_typeid_ksu_ksud_exit",
		"__kcfi_typeid_ksu_ksud_init",
		"__kcfi_typeid_ksu_persistent_allow_list",
		"__kcfi_typeid_ksu_selinux_hide_drop_backup_if_unused",
		"__kcfi_typeid_ksu_selinux_hide_exit",
		"__kcfi_typeid_ksu_selinux_hide_handle_post_fs_data",
		"__kcfi_typeid_ksu_selinux_hide_handle_second_stage",
		"__kcfi_typeid_ksu_selinux_hide_init",
		"__kcfi_typeid_ksu_throne_tracker_exit",
		"__kcfi_typeid_ksu_throne_tracker_init",
		"__kcfi_typeid_manager_or_root",
		"__kcfi_typeid_noop_llseek",
		"__kcfi_typeid_only_manager",
		"__kcfi_typeid_only_root",
		"__kcfi_typeid_require_load_policy_perm",
		"__kcfi_typeid_setup_ksu_cred",
		"__ksu_is_allow_uid",
		"__ksu_is_allow_uid_for_current",
		"__param_allow_shell",
		"__param_block_modules",
		"__param_force_feature",
		"__param_norc",
		"__param_preinit",
		"__param_str_allow_shell",
		"__param_str_block_modules",
		"__param_str_force_feature",
		"__param_str_norc",
		"__param_str_preinit",
		"add_rule",
		"add_rule_raw",
		"add_try_umount",
		"add_type",
		"add_type_rule",
		"add_typeattribute",
		"add_xperm_rule",
		"add_xperm_rule_raw",
		"allow_list",
		"allow_list_count",
		"allow_shell",
		"allowed_for_su",
		"allowlist_mutex",
		"always_allow",
		"anon_inode_mnt",
		"anon_ksu_fops",
		"anon_ksu_ioctl",
		"anon_ksu_release",
		"apply_kernelsu_rules",
		"backup_sepolicy",
		"block_modules",
		"block_modules_param_ops",
		"block_modules_param_set",
		"cache_sid",
		"cached_adbd_sid",
		"cached_init_sid",
		"cached_manager_apk_path",
		"cached_su_sid",
		"cached_zygote_sid",
		"check_argv",
		"check_block",
		"copy_config_to_buf",
		"default_non_root_profile",
		"default_non_root_profile.0",
		"default_root_profile",
		"disable_seccomp",
		"do_check_fastbootd",
		"do_check_safemode",
		"do_disable_escape_to_root",
		"do_get_allow_list",
		"do_get_allow_list_common",
		"do_get_app_profile",
		"do_get_deny_list",
		"do_get_feature",
		"do_get_info",
		"do_get_info_legacy",
		"do_get_manager_appid",
		"do_get_sulog_fd",
		"do_get_wrapper_fd",
		"do_grant_root",
		"do_lookup_symbols",
		"do_manage_mark",
		"do_new_get_allow_list",
		"do_new_get_allow_list_common",
		"do_new_get_deny_list",
		"do_nuke_ext4_sysfs",
		"do_persistent_allow_list",
		"do_report_event",
		"do_report_event.boot_complete_lock",
		"do_report_event.post_fs_data_lock",
		"do_report_event.services_started",
		"do_set_app_profile",
		"do_set_feature",
		"do_set_init_pgrp",
		"do_set_sepolicy",
		"do_uid_granted_root",
		"do_uid_should_umount",
		"escape_to_root_for_adb_root",
		"escape_to_root_for_init",
		"escape_with_root_profile",
		"fake_cmdline_or_bootconfig",
		"fake_status",
		"fake_status_initialize_key",
		"feature_handlers",
		"feature_mutex",
		"feature_names",
		"filenametr_cmp",
		"filenametr_hash",
		"find_kernel_symbol_exact",
		"find_kernel_symbol_exact_cb",
		"fops_proxy",
		"force_feature_param_ops",
		"force_feature_param_set",
		"forced_mask",
		"forced_pending",
		"forced_values",
		"fsnotify_ops",
		"g",
		"g_watch",
		"get_avtab_node",
		"get_pkg_from_apk_dir_path",
		"get_user_arg_ptr",
		"getenforce",
		"handle_sepolicy",
		"initialize_fake_status",
		"is_adbd",
		"is_first_zygote",
		"is_init",
		"is_init_second_stage_not_executed",
		"is_ksu_domain",
		"is_libadbroot_ok",
		"is_libadbroot_ok.kLibAdbRoot",
		"is_manager_apk",
		"is_selinux_setup",
		"is_selinux_setup.expected",
		"is_task_ksu_domain",
		"is_uid_exist",
		"is_zygote",
		"kallsyms_on_each_match_symbol_fn",
		"kernel_adb_root_feature_get",
		"kernel_adb_root_feature_set",
		"KERNEL_SU_RC",
		"kernel_umount_feature_get",
		"kernel_umount_feature_set",
		"kernel_umount_handler",
		"kernelsu_exit",
		"kernelsu_init",
		"ksu_adb_root",
		"ksu_adb_root_exit",
		"ksu_adb_root_handle_execveat",
		"ksu_adb_root_handler",
		"ksu_adb_root_init",
		"ksu_advance_original_types",
		"ksu_allow",
		"ksu_allowlist_exit",
		"ksu_allowlist_init",
		"ksu_allowxperm",
		"ksu_attribute",
		"ksu_auditallow",
		"ksu_auditallowxperm",
		"ksu_batch_cb",
		"ksu_batch_entry_cmp",
		"ksu_batch_key_cmp",
		"ksu_boot_completed",
		"ksu_create_file_wrapper",
		"ksu_cred",
		"ksu_defer_track_throne",
		"ksu_deny",
		"ksu_destroy_sepolicy",
		"ksu_dontaudit",
		"ksu_dontauditxperm",
		"ksu_dup_sepolicy",
		"ksu_enforce",
		"ksu_event_queue_close",
		"ksu_event_queue_destroy",
		"ksu_event_queue_drop",
		"ksu_event_queue_has_data",
		"ksu_event_queue_init",
		"ksu_event_queue_init.__key",
		"ksu_event_queue_init.__key.1",
		"ksu_event_queue_poll",
		"ksu_event_queue_push",
		"ksu_event_queue_read",
		"ksu_exists",
		"ksu_feature_apply_forced",
		"ksu_feature_exit",
		"ksu_feature_init",
		"ksu_feature_is_forced",
		"ksu_file_sid",
		"ksu_file_wrapper_d_ops",
		"ksu_file_wrapper_init",
		"ksu_file_wrapper_inode_fops",
		"ksu_first_match_cb",
		"ksu_genfscon",
		"ksu_get_allow_list",
		"ksu_get_app_profile",
		"ksu_get_feature",
		"ksu_get_root_profile",
		"ksu_handle_execveat",
		"ksu_handle_execveat_init",
		"ksu_handle_execveat_ksud",
		"ksu_handle_execveat_ksud.app_process",
		"ksu_handle_execveat_ksud.system_bin_init",
		"ksu_handle_execveat_sucompat",
		"ksu_handle_faccessat",
		"ksu_handle_inode_event",
		"ksu_handle_input_handle_event",
		"ksu_handle_post_execveat_sucompat",
		"ksu_handle_setresuid",
		"ksu_handle_stat",
		"ksu_handle_sys_read",
		"ksu_handle_sys_reboot",
		"ksu_handle_umount",
		"ksu_handle_vfs_fstat",
		"ksu_init_symbol_resolver",
		"ksu_install_fd",
		"ksu_install_fd_tw_func",
		"ksu_install_fd_with_permissions",
		"ksu_install_file_wrapper",
		"ksu_install_rc_hook",
		"ksu_install_rc_hook.rc_hooked",
		"ksu_install_su_fd",
		"ksu_install_sulog_fd",
		"ksu_ioctl_handlers",
		"ksu_is_fastbootd_requested",
		"ksu_is_init_rc_hook_enabled",
		"ksu_is_input_hook_enabled",
		"ksu_is_safe_mode",
		"ksu_is_safe_mode.safe_mode",
		"ksu_is_su_session_fd",
		"ksu_is_uid_granted_root",
		"ksu_kernel_umount_enabled",
		"ksu_kernel_umount_exit",
		"ksu_kernel_umount_init",
		"ksu_ksud_exit",
		"ksu_ksud_init",
		"ksu_load_allow_list",
		"ksu_lookup_kernel_symbols",
		"ksu_manager_appid",
		"ksu_module_blacklist_exit",
		"ksu_module_blacklist_init",
		"ksu_module_mounted",
		"ksu_no_custom_rc",
		"ksu_observer_exit",
		"ksu_observer_init",
		"ksu_ops",
		"ksu_original_types_generation",
		"ksu_original_types_limit",
		"ksu_original_types_policy",
		"ksu_permissive",
		"ksu_persistent_allow_list",
		"ksu_preinit_enabled",
		"ksu_preinit_enabled_param",
		"ksu_preinit_exit",
		"ksu_preinit_file",
		"ksu_preinit_handle_execve",
		"ksu_preinit_handle_post_execveat",
		"ksu_preinit_init",
		"ksu_preinit_release",
		"ksu_preinit_runner_end",
		"ksu_preinit_runner_start",
		"ksu_prune_allowlist",
		"ksu_put_app_profile",
		"ksu_put_root_profile",
		"ksu_rc_len",
		"ksu_rc_pos",
		"ksu_register_feature_handler",
		"ksu_resolve_symbol_for_functable_hook",
		"ksu_seccomp_allow_cache",
		"ksu_seccomp_clear_cache",
		"ksu_selinux_hide_drop_backup_if_unused",
		"ksu_selinux_hide_enabled",
		"ksu_selinux_hide_exit",
		"ksu_selinux_hide_handle_post_fs_data",
		"ksu_selinux_hide_handle_second_stage",
		"ksu_selinux_hide_init",
		"ksu_selinux_hide_running",
		"ksu_selinux_inode",
		"ksu_selinux_superblock",
		"ksu_set_app_profile",
		"ksu_set_feature",
		"ksu_set_original_types",
		"ksu_setuid_hook_exit",
		"ksu_setuid_hook_init",
		"ksu_setup_preinit_file",
		"ksu_sha256",
		"ksu_shell_su_adb_only",
		"ksu_shell_su_adb_only_exit",
		"ksu_shell_su_adb_only_init",
		"ksu_shell_su_allowed_for_current",
		"ksu_su_compat_enabled",
		"ksu_sucompat_exit",
		"ksu_sucompat_init",
		"ksu_sulog_capture",
		"ksu_sulog_capture_sucompat",
		"ksu_sulog_emit_grant_root",
		"ksu_sulog_emit_pending",
		"ksu_sulog_enabled",
		"ksu_sulog_events_exit",
		"ksu_sulog_events_init",
		"ksu_sulog_exit",
		"ksu_sulog_fd_active",
		"ksu_sulog_fd_exit",
		"ksu_sulog_fd_init",
		"ksu_sulog_fd_lock",
		"ksu_sulog_fops",
		"ksu_sulog_get_queue",
		"ksu_sulog_init",
		"ksu_sulog_is_enabled",
		"ksu_sulog_poll",
		"ksu_sulog_read",
		"ksu_sulog_release",
		"ksu_supercall_cleanup_state",
		"ksu_supercall_dump_commands",
		"ksu_supercall_handle_ioctl",
		"ksu_supercall_handle_ioctl._rs",
		"ksu_supercall_handle_ioctl._rs.1",
		"ksu_supercall_reboot_handler",
		"ksu_supercalls_exit",
		"ksu_supercalls_init",
		"ksu_throne_tracker_exit",
		"ksu_throne_tracker_init",
		"ksu_track_throne_tw_func",
		"ksu_type",
		"ksu_type_change",
		"ksu_type_is_original",
		"ksu_type_member",
		"ksu_type_transition",
		"ksu_typeattribute",
		"ksu_uid_should_umount",
		"ksu_unregister_feature_handler",
		"ksu_wrapper_compat_ioctl",
		"ksu_wrapper_copy_file_range",
		"ksu_wrapper_d_dname",
		"ksu_wrapper_d_release",
		"ksu_wrapper_fadvise",
		"ksu_wrapper_fallocate",
		"ksu_wrapper_fasync",
		"ksu_wrapper_flock",
		"ksu_wrapper_flush",
		"ksu_wrapper_fsync",
		"ksu_wrapper_get_unmapped_area",
		"ksu_wrapper_iopoll",
		"ksu_wrapper_iterate",
		"ksu_wrapper_iterate_shared",
		"ksu_wrapper_llseek",
		"ksu_wrapper_lock",
		"ksu_wrapper_mmap",
		"ksu_wrapper_open",
		"ksu_wrapper_poll",
		"ksu_wrapper_read",
		"ksu_wrapper_read_iter",
		"ksu_wrapper_release",
		"ksu_wrapper_remap_file_range",
		"ksu_wrapper_sendpage",
		"ksu_wrapper_setlease",
		"ksu_wrapper_show_fdinfo",
		"ksu_wrapper_splice_read",
		"ksu_wrapper_splice_write",
		"ksu_wrapper_unlocked_ioctl",
		"ksu_wrapper_write",
		"ksu_wrapper_write_iter",
		"ksud_path",
		"LH_SUS_PATH_LOOP",
		"load_module_rc_once",
		"load_module_rc_once.loaded",
		"lookup_symbol_variant_cb",
		"manager_or_root",
		"module_rc_buf",
		"module_rc_len",
		"module_rc_pos",
		"mount_list",
		"mount_list_lock",
		"my_actor",
		"my_uname",
		"nuke_ext4_sysfs",
		"on_boot_completed",
		"on_module_mounted",
		"on_post_fs_data",
		"on_post_fs_data.done",
		"only_manager",
		"only_root",
		"orig_read",
		"orig_read_iter",
		"priority_uid_filter_bitmap",
		"put_perm_data",
		"read_iter_proxy",
		"read_proxy",
		"require_load_policy_perm",
		"reset_avc_cache",
		"root_groups",
		"sdcard_cleanup_dwork",
		"sdcard_cleanup_scheduled",
		"search_manager",
		"selinux_hide_feature_get",
		"selinux_hide_feature_set",
		"selinux_hide_handler",
		"selinux_hide_mutex",
		"set_type_state",
		"setenforce",
		"setup_groups",
		"setup_ksu_cred",
		"setup_ld_preload",
		"setup_ld_preload.kLdLibraryPath",
		"setup_ld_preload.kLdPreload",
		"setup_mount_ns",
		"setup_selinux",
		"sh_path",
		"shell_su_adb_only_feature_get",
		"shell_su_adb_only_feature_set",
		"shell_su_adb_only_handler",
		"su_compat_feature_get",
		"su_compat_feature_set",
		"su_compat_handler",
		"su_path",
		"sulog_feature_get",
		"sulog_feature_set",
		"sulog_handler",
		"sulog_queue",
		"SUS_AVD_ALLOWED_HLIST",
		"sus_path_uid_filter_bitmap",
		"SUS_TYPE_HLIST",
		"susfs_add_sus_avd_allowed_by_type",
		"susfs_add_sus_avd_allowed_by_type._rs",
		"susfs_add_sus_map",
		"susfs_add_sus_path",
		"susfs_add_sus_path_loop",
		"susfs_add_sus_type",
		"susfs_add_sus_type._rs",
		"susfs_alloc_non_unshare_ksu_vfsmnt",
		"susfs_bootconfig_fake_list",
		"susfs_enable_log",
		"susfs_extra_works",
		"susfs_fake_bootconfig_value",
		"susfs_fake_cmdline_or_bootconfig_seqlock",
		"susfs_fake_qstr_name",
		"susfs_get_current_sid",
		"susfs_get_enabled_features",
		"susfs_get_non_sus_mnt_id_from_mnt",
		"susfs_get_non_sus_vfsmnt_from_vfsmnt",
		"susfs_get_sid_from_name",
		"susfs_handle_sdcard_inode_event",
		"susfs_init",
		"susfs_init_sid",
		"susfs_is_avc_log_spoofing_enabled",
		"susfs_is_current_init_domain",
		"susfs_is_current_ksu_domain",
		"susfs_is_current_zygote_domain",
		"susfs_is_current_zygote_next_domain",
		"susfs_is_fake_cmdline_or_bootconfig_buffer_set",
		"susfs_is_hide_sus_mnts_for_non_su_procs_enabled",
		"susfs_is_inode_sus_path",
		"susfs_is_log_enabled",
		"susfs_is_priority_uid_filtered",
		"susfs_is_sdcard_android_data_not_decrypted",
		"susfs_is_sid_equal",
		"susfs_is_sus_type_rcu",
		"susfs_is_uid_allowed_for_sus_path",
		"susfs_is_uname_spoof_buffer_set",
		"susfs_ksu_sid",
		"susfs_mutex_lock_priority_uid_filter",
		"susfs_mutex_lock_sus_avd_allowed_hlist",
		"susfs_mutex_lock_sus_path",
		"susfs_mutex_lock_sus_path_uid_filter",
		"susfs_mutex_lock_sus_type",
		"susfs_parse_priority_app_names",
		"susfs_parse_priority_app_strings",
		"susfs_parse_sus_path_app_names",
		"susfs_parse_sus_path_app_strings",
		"susfs_priority_app_strings",
		"susfs_priority_app_strings_running",
		"susfs_priority_app_strings_worker",
		"susfs_priv_app_sid",
		"susfs_run_extra_works",
		"susfs_sdcard_cleanup_fn",
		"susfs_sdcard_monitor_fn",
		"susfs_security_compute_av_user",
		"susfs_security_context_str_to_sid",
		"susfs_security_context_to_sid",
		"susfs_security_context_to_sid_core",
		"susfs_security_context_to_sid_default",
		"susfs_security_context_to_sid_force",
		"susfs_set_avc_log_spoofing",
		"susfs_set_batch_sid",
		"susfs_set_cmdline_or_bootconfig",
		"susfs_set_hide_sus_mnts_for_non_su_procs",
		"susfs_set_priority_uid_filter",
		"susfs_set_priority_uid_filter.is_uid_filter_set_before",
		"susfs_set_sus_path_uid_filter",
		"susfs_set_sus_path_uid_filter.is_uid_filter_set_before",
		"susfs_set_uname",
		"susfs_show_mountinfo",
		"susfs_show_variant",
		"susfs_show_version",
		"susfs_show_vfsmnt",
		"susfs_show_vfsstat",
		"susfs_spoof_avd_allowed_rcu",
		"susfs_spoof_cmdline_or_bootconfig",
		"susfs_spoof_uname",
		"susfs_srcu_sus_path_loop",
		"susfs_srcu_sus_path_loop_srcu_data",
		"susfs_start_sdcard_monitor_fn",
		"susfs_sus_path_app_strings",
		"susfs_sus_path_app_strings_running",
		"susfs_sus_path_app_strings_worker",
		"susfs_switch_to_ksu_domain",
		"susfs_uname_seqlock",
		"susfs_zygote_next_sid",
		"susfs_zygote_sid",
		"throne_tracker_mutex",
		"track_throne",
		"volumedown_pressed_count",
		"volumeup_pressed_count",
		NULL
	};

	const char * const *p;

	if (ksu_susfs_symbol_hide) {
		/*
		 * LTO renames local symbols (foo.llvm.<hash>) and static locals
		 * get a suffix too (foo.real_func); match the list on the part
		 * before the first dot.
		 */
		size_t base_len = strcspn(name, ".");

		for (p = ksu_susfs_prefixes; *p; p++)
			if (strlen(*p) == base_len && !strncmp(name, *p, base_len))
				return true;
		/*
		 * The list above names the symbols of upstream KernelSU; this
		 * tree carries KernelSU-Next, which has symbols of its own.
		 * Nothing outside KernelSU and SUSFS uses these prefixes.
		 */
		for (p = ksu_susfs_name_prefixes; *p; p++)
			if (!strncmp(name, *p, strlen(*p)))
				return true;
	}

	if (type == 'u' || type == 'n')
		return true;

	if (toupper(type) == 'A') {
		/* Keep these useful absolute symbols */
		if (strcmp(name, "__kernel_syscall_via_break") &&
		    strcmp(name, "__kernel_syscall_via_epc") &&
		    strcmp(name, "__kernel_sigtramp") &&
		    strcmp(name, "__gp"))
			return true;
	}

	return false;
}

static void check_symbol_range(const char *sym, unsigned long long addr,
			       struct addr_range *ranges, int entries)
{
	size_t i;
	struct addr_range *ar;

	for (i = 0; i < entries; ++i) {
		ar = &ranges[i];

		if (strcmp(sym, ar->start_sym) == 0) {
			ar->start = addr;
			return;
		} else if (strcmp(sym, ar->end_sym) == 0) {
			ar->end = addr;
			return;
		}
	}
}

static struct sym_entry *read_symbol(FILE *in, char **buf, size_t *buf_len)
{
	char *name, type, *p;
	unsigned long long addr;
	size_t len;
	ssize_t readlen;
	struct sym_entry *sym;

	errno = 0;
	readlen = getline(buf, buf_len, in);
	if (readlen < 0) {
		if (errno) {
			perror("read_symbol");
			exit(EXIT_FAILURE);
		}
		return NULL;
	}

	if ((*buf)[readlen - 1] == '\n')
		(*buf)[readlen - 1] = 0;

	addr = strtoull(*buf, &p, 16);

	if (*buf == p || *p++ != ' ' || !isascii((type = *p++)) || *p++ != ' ') {
		fprintf(stderr, "line format error\n");
		exit(EXIT_FAILURE);
	}

	name = p;
	len = strlen(name);

	if (len >= KSYM_NAME_LEN) {
		fprintf(stderr, "Symbol %s too long for kallsyms (%zu >= %d).\n"
				"Please increase KSYM_NAME_LEN both in kernel and kallsyms.c\n",
			name, len, KSYM_NAME_LEN);
		return NULL;
	}

	if (strcmp(name, "_text") == 0)
		_text = addr;

	/* Ignore most absolute/undefined (?) symbols. */
	if (is_ignored_symbol(name, type))
		return NULL;

	check_symbol_range(name, addr, text_ranges, ARRAY_SIZE(text_ranges));
	check_symbol_range(name, addr, &percpu_range, 1);

	/* include the type field in the symbol name, so that it gets
	 * compressed together */
	len++;

	sym = xmalloc(sizeof(*sym) + len + 1);
	sym->addr = addr;
	sym->len = len;
	sym->sym[0] = type;
	strcpy(sym_name(sym), name);
	sym->percpu_absolute = false;

	return sym;
}

static int symbol_in_range(const struct sym_entry *s,
			   const struct addr_range *ranges, int entries)
{
	size_t i;
	const struct addr_range *ar;

	for (i = 0; i < entries; ++i) {
		ar = &ranges[i];

		if (s->addr >= ar->start && s->addr <= ar->end)
			return 1;
	}

	return 0;
}

static bool string_starts_with(const char *s, const char *prefix)
{
	return strncmp(s, prefix, strlen(prefix)) == 0;
}

static int symbol_valid(const struct sym_entry *s)
{
	const char *name = sym_name(s);

	/* if --all-symbols is not specified, then symbols outside the text
	 * and inittext sections are discarded */
	if (!all_symbols) {
		/*
		 * Symbols starting with __start and __stop are used to denote
		 * section boundaries, and should always be included:
		 */
		if (string_starts_with(name, "__start_") ||
		    string_starts_with(name, "__stop_"))
			return 1;

		if (symbol_in_range(s, text_ranges,
				    ARRAY_SIZE(text_ranges)) == 0)
			return 0;
		/* Corner case.  Discard any symbols with the same value as
		 * _etext _einittext; they can move between pass 1 and 2 when
		 * the kallsyms data are added.  If these symbols move then
		 * they may get dropped in pass 2, which breaks the kallsyms
		 * rules.
		 */
		if ((s->addr == text_range_text->end &&
		     strcmp(name, text_range_text->end_sym)) ||
		    (s->addr == text_range_inittext->end &&
		     strcmp(name, text_range_inittext->end_sym)))
			return 0;
	}

	return 1;
}

/* remove all the invalid symbols from the table */
static void shrink_table(void)
{
	unsigned int i, pos;

	pos = 0;
	for (i = 0; i < table_cnt; i++) {
		if (symbol_valid(table[i])) {
			if (pos != i)
				table[pos] = table[i];
			pos++;
		} else {
			free(table[i]);
		}
	}
	table_cnt = pos;
}

static void read_map(const char *in)
{
	FILE *fp;
	struct sym_entry *sym;
	char *buf = NULL;
	size_t buflen = 0;

	fp = fopen(in, "r");
	if (!fp) {
		perror(in);
		exit(1);
	}

	while (!feof(fp)) {
		sym = read_symbol(fp, &buf, &buflen);
		if (!sym)
			continue;

		sym->seq = table_cnt;

		if (table_cnt >= table_size) {
			table_size += 10000;
			table = xrealloc(table, sizeof(*table) * table_size);
		}

		table[table_cnt++] = sym;
	}

	free(buf);
	fclose(fp);
}

static void output_label(const char *label)
{
	printf(".globl %s\n", label);
	printf("\tALGN\n");
	printf("%s:\n", label);
}

/* uncompress a compressed symbol. When this function is called, the best table
 * might still be compressed itself, so the function needs to be recursive */
static int expand_symbol(const unsigned char *data, int len, char *result)
{
	int c, rlen, total=0;

	while (len) {
		c = *data;
		/* if the table holds a single char that is the same as the one
		 * we are looking for, then end the search */
		if (best_table[c][0]==c && best_table_len[c]==1) {
			*result++ = c;
			total++;
		} else {
			/* if not, recurse and expand */
			rlen = expand_symbol(best_table[c], best_table_len[c], result);
			total += rlen;
			result += rlen;
		}
		data++;
		len--;
	}
	*result=0;

	return total;
}

static bool symbol_absolute(const struct sym_entry *s)
{
	return s->percpu_absolute;
}

static int compare_names(const void *a, const void *b)
{
	int ret;
	const struct sym_entry *sa = *(const struct sym_entry **)a;
	const struct sym_entry *sb = *(const struct sym_entry **)b;

	ret = strcmp(sym_name(sa), sym_name(sb));
	if (!ret) {
		if (sa->addr > sb->addr)
			return 1;
		else if (sa->addr < sb->addr)
			return -1;

		/* keep old order */
		return (int)(sa->seq - sb->seq);
	}

	return ret;
}

static void sort_symbols_by_name(void)
{
	qsort(table, table_cnt, sizeof(table[0]), compare_names);
}

static void write_src(void)
{
	unsigned int i, k, off;
	unsigned int best_idx[256];
	unsigned int *markers, markers_cnt;
	char buf[KSYM_NAME_LEN];

	printf("#include <asm/bitsperlong.h>\n");
	printf("#if BITS_PER_LONG == 64\n");
	printf("#define PTR .quad\n");
	printf("#define ALGN .balign 8\n");
	printf("#else\n");
	printf("#define PTR .long\n");
	printf("#define ALGN .balign 4\n");
	printf("#endif\n");

	printf("\t.section .rodata, \"a\"\n");

	output_label("kallsyms_num_syms");
	printf("\t.long\t%u\n", table_cnt);
	printf("\n");

	/* table of offset markers, that give the offset in the compressed stream
	 * every 256 symbols */
	markers_cnt = (table_cnt + 255) / 256;
	markers = xmalloc(sizeof(*markers) * markers_cnt);

	output_label("kallsyms_names");
	off = 0;
	for (i = 0; i < table_cnt; i++) {
		if ((i & 0xFF) == 0)
			markers[i >> 8] = off;
		table[i]->seq = i;

		/* There cannot be any symbol of length zero. */
		if (table[i]->len == 0) {
			fprintf(stderr, "kallsyms failure: "
				"unexpected zero symbol length\n");
			exit(EXIT_FAILURE);
		}

		/* Only lengths that fit in up-to-two-byte ULEB128 are supported. */
		if (table[i]->len > 0x3FFF) {
			fprintf(stderr, "kallsyms failure: "
				"unexpected huge symbol length\n");
			exit(EXIT_FAILURE);
		}

		/* Encode length with ULEB128. */
		if (table[i]->len <= 0x7F) {
			/* Most symbols use a single byte for the length. */
			printf("\t.byte 0x%02x", table[i]->len);
			off += table[i]->len + 1;
		} else {
			/* "Big" symbols use two bytes. */
			printf("\t.byte 0x%02x, 0x%02x",
				(table[i]->len & 0x7F) | 0x80,
				(table[i]->len >> 7) & 0x7F);
			off += table[i]->len + 2;
		}
		for (k = 0; k < table[i]->len; k++)
			printf(", 0x%02x", table[i]->sym[k]);

		/*
		 * Now that we wrote out the compressed symbol name, restore the
		 * original name and print it in the comment.
		 */
		expand_symbol(table[i]->sym, table[i]->len, buf);
		strcpy((char *)table[i]->sym, buf);
		printf("\t/* %s */\n", table[i]->sym);
	}
	printf("\n");

	output_label("kallsyms_markers");
	for (i = 0; i < markers_cnt; i++)
		printf("\t.long\t%u\n", markers[i]);
	printf("\n");

	free(markers);

	output_label("kallsyms_token_table");
	off = 0;
	for (i = 0; i < 256; i++) {
		best_idx[i] = off;
		expand_symbol(best_table[i], best_table_len[i], buf);
		printf("\t.asciz\t\"%s\"\n", buf);
		off += strlen(buf) + 1;
	}
	printf("\n");

	output_label("kallsyms_token_index");
	for (i = 0; i < 256; i++)
		printf("\t.short\t%d\n", best_idx[i]);
	printf("\n");

	output_label("kallsyms_offsets");

	for (i = 0; i < table_cnt; i++) {
		/*
		 * Use the offset relative to the lowest value
		 * encountered of all relative symbols, and emit
		 * non-relocatable fixed offsets that will be fixed
		 * up at runtime.
		 */

		long long offset;
		bool overflow;

		if (!absolute_percpu) {
			offset = table[i]->addr - relative_base;
			overflow = offset < 0 || offset > UINT_MAX;
		} else if (symbol_absolute(table[i])) {
			offset = table[i]->addr;
			overflow = offset < 0 || offset > INT_MAX;
		} else {
			offset = relative_base - table[i]->addr - 1;
			overflow = offset < INT_MIN || offset >= 0;
		}
		if (overflow) {
			fprintf(stderr, "kallsyms failure: "
				"%s symbol value %#llx out of range in relative mode\n",
				symbol_absolute(table[i]) ? "absolute" : "relative",
				table[i]->addr);
			exit(EXIT_FAILURE);
		}
		printf("\t.long\t%#x\t/* %s */\n", (int)offset, table[i]->sym);
	}
	printf("\n");

	output_label("kallsyms_relative_base");
	/* Provide proper symbols relocatability by their '_text' relativeness. */
	if (_text <= relative_base)
		printf("\tPTR\t_text + %#llx\n", relative_base - _text);
	else
		printf("\tPTR\t_text - %#llx\n", _text - relative_base);
	printf("\n");

	sort_symbols_by_name();
	output_label("kallsyms_seqs_of_names");
	for (i = 0; i < table_cnt; i++)
		printf("\t.byte 0x%02x, 0x%02x, 0x%02x\t/* %s */\n",
			(unsigned char)(table[i]->seq >> 16),
			(unsigned char)(table[i]->seq >> 8),
			(unsigned char)(table[i]->seq >> 0),
		       table[i]->sym);
	printf("\n");
}


/* table lookup compression functions */

/* count all the possible tokens in a symbol */
static void learn_symbol(const unsigned char *symbol, int len)
{
	int i;

	for (i = 0; i < len - 1; i++)
		token_profit[ symbol[i] + (symbol[i + 1] << 8) ]++;
}

/* decrease the count for all the possible tokens in a symbol */
static void forget_symbol(const unsigned char *symbol, int len)
{
	int i;

	for (i = 0; i < len - 1; i++)
		token_profit[ symbol[i] + (symbol[i + 1] << 8) ]--;
}

/* do the initial token count */
static void build_initial_token_table(void)
{
	unsigned int i;

	for (i = 0; i < table_cnt; i++)
		learn_symbol(table[i]->sym, table[i]->len);
}

static unsigned char *find_token(unsigned char *str, int len,
				 const unsigned char *token)
{
	int i;

	for (i = 0; i < len - 1; i++) {
		if (str[i] == token[0] && str[i+1] == token[1])
			return &str[i];
	}
	return NULL;
}

/* replace a given token in all the valid symbols. Use the sampled symbols
 * to update the counts */
static void compress_symbols(const unsigned char *str, int idx)
{
	unsigned int i, len, size;
	unsigned char *p1, *p2;

	for (i = 0; i < table_cnt; i++) {

		len = table[i]->len;
		p1 = table[i]->sym;

		/* find the token on the symbol */
		p2 = find_token(p1, len, str);
		if (!p2) continue;

		/* decrease the counts for this symbol's tokens */
		forget_symbol(table[i]->sym, len);

		size = len;

		do {
			*p2 = idx;
			p2++;
			size -= (p2 - p1);
			memmove(p2, p2 + 1, size);
			p1 = p2;
			len--;

			if (size < 2) break;

			/* find the token on the symbol */
			p2 = find_token(p1, size, str);

		} while (p2);

		table[i]->len = len;

		/* increase the counts for this symbol's new tokens */
		learn_symbol(table[i]->sym, len);
	}
}

/* search the token with the maximum profit */
static int find_best_token(void)
{
	int i, best, bestprofit;

	bestprofit=-10000;
	best = 0;

	for (i = 0; i < 0x10000; i++) {
		if (token_profit[i] > bestprofit) {
			best = i;
			bestprofit = token_profit[i];
		}
	}
	return best;
}

/* this is the core of the algorithm: calculate the "best" table */
static void optimize_result(void)
{
	int i, best;

	/* using the '\0' symbol last allows compress_symbols to use standard
	 * fast string functions */
	for (i = 255; i >= 0; i--) {

		/* if this table slot is empty (it is not used by an actual
		 * original char code */
		if (!best_table_len[i]) {

			/* find the token with the best profit value */
			best = find_best_token();
			if (token_profit[best] == 0)
				break;

			/* place it in the "best" table */
			best_table_len[i] = 2;
			best_table[i][0] = best & 0xFF;
			best_table[i][1] = (best >> 8) & 0xFF;

			/* replace this token in all the valid symbols */
			compress_symbols(best_table[i], i);
		}
	}
}

/* start by placing the symbols that are actually used on the table */
static void insert_real_symbols_in_table(void)
{
	unsigned int i, j, c;

	for (i = 0; i < table_cnt; i++) {
		for (j = 0; j < table[i]->len; j++) {
			c = table[i]->sym[j];
			best_table[c][0]=c;
			best_table_len[c]=1;
		}
	}
}

static void optimize_token_table(void)
{
	build_initial_token_table();

	insert_real_symbols_in_table();

	optimize_result();
}

/* guess for "linker script provide" symbol */
static int may_be_linker_script_provide_symbol(const struct sym_entry *se)
{
	const char *symbol = sym_name(se);
	int len = se->len - 1;

	if (len < 8)
		return 0;

	if (symbol[0] != '_' || symbol[1] != '_')
		return 0;

	/* __start_XXXXX */
	if (!memcmp(symbol + 2, "start_", 6))
		return 1;

	/* __stop_XXXXX */
	if (!memcmp(symbol + 2, "stop_", 5))
		return 1;

	/* __end_XXXXX */
	if (!memcmp(symbol + 2, "end_", 4))
		return 1;

	/* __XXXXX_start */
	if (!memcmp(symbol + len - 6, "_start", 6))
		return 1;

	/* __XXXXX_end */
	if (!memcmp(symbol + len - 4, "_end", 4))
		return 1;

	return 0;
}

static int compare_symbols(const void *a, const void *b)
{
	const struct sym_entry *sa = *(const struct sym_entry **)a;
	const struct sym_entry *sb = *(const struct sym_entry **)b;
	int wa, wb;

	/* sort by address first */
	if (sa->addr > sb->addr)
		return 1;
	if (sa->addr < sb->addr)
		return -1;

	/* sort by "weakness" type */
	wa = (sa->sym[0] == 'w') || (sa->sym[0] == 'W');
	wb = (sb->sym[0] == 'w') || (sb->sym[0] == 'W');
	if (wa != wb)
		return wa - wb;

	/* sort by "linker script provide" type */
	wa = may_be_linker_script_provide_symbol(sa);
	wb = may_be_linker_script_provide_symbol(sb);
	if (wa != wb)
		return wa - wb;

	/* sort by the number of prefix underscores */
	wa = strspn(sym_name(sa), "_");
	wb = strspn(sym_name(sb), "_");
	if (wa != wb)
		return wa - wb;

	/* sort by initial order, so that other symbols are left undisturbed */
	return sa->seq - sb->seq;
}

static void sort_symbols(void)
{
	qsort(table, table_cnt, sizeof(table[0]), compare_symbols);
}

static void make_percpus_absolute(void)
{
	unsigned int i;

	for (i = 0; i < table_cnt; i++)
		if (symbol_in_range(table[i], &percpu_range, 1)) {
			/*
			 * Keep the 'A' override for percpu symbols to
			 * ensure consistent behavior compared to older
			 * versions of this tool.
			 */
			table[i]->sym[0] = 'A';
			table[i]->percpu_absolute = true;
		}
}

/* find the minimum non-absolute symbol address */
static void record_relative_base(void)
{
	unsigned int i;

	for (i = 0; i < table_cnt; i++)
		if (!symbol_absolute(table[i])) {
			/*
			 * The table is sorted by address.
			 * Take the first non-absolute symbol value.
			 */
			relative_base = table[i]->addr;
			return;
		}
}

int main(int argc, char **argv)
{
	while (1) {
		static const struct option long_options[] = {
			{"all-symbols",     no_argument, &all_symbols,     1},
			{"absolute-percpu", no_argument, &absolute_percpu, 1},
			{"ksu-susfs-symbol-hide",  no_argument, &ksu_susfs_symbol_hide,     1},
			{},
		};

		int c = getopt_long(argc, argv, "", long_options, NULL);

		if (c == -1)
			break;
		if (c != 0)
			usage();
	}

	if (optind >= argc)
		usage();

	read_map(argv[optind]);
	shrink_table();
	if (absolute_percpu)
		make_percpus_absolute();
	sort_symbols();
	record_relative_base();
	optimize_token_table();
	write_src();

	return 0;
}
