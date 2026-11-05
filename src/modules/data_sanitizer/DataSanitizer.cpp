/****************************************************************************
 * DataSanitizer.cpp
 *
 * See DataSanitizer.hpp for the feature description.
 *
 * ORDER MATTERS. Sanitization runs key-region-first so that an interruption
 * (power loss mid-wipe) still leaves the logs undecryptable. Bulk overwrite is
 * best-effort and runs last.
 *
 * ON GUARANTEES: SD cards remap logical blocks internally (FTL / wear
 * levelling). Overwriting a logical block does not guarantee the original
 * physical block is gone. The only hard guarantee here comes from encrypted
 * logging (CONFIG_BOARD_CRYPTO) plus destruction of the wrapped key. Do not
 * describe raw overwrite as a certified sanitization method.
 ****************************************************************************/

#include "DataSanitizer.hpp"

#include <px4_platform_common/log.h>
#include <parameters/param.h>

#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>

/* _s / _ms / _us literals live in this namespace (drv_hrt.h). */
using namespace time_literals;

/* Weak reference to the logger module entry point. Declared weak so that a
 * build with CONFIG_MODULES_LOGGER=n still links. VEHICLE_CMD_LOGGING_STOP
 * only stops the MAVLink backend, so stopping SD logging needs this. */
extern "C" __attribute__((weak)) int logger_main(int argc, char *argv[]);

DataSanitizer::DataSanitizer() :
	ModuleParams(nullptr)
{
}

void
DataSanitizer::run()
{
	/* Poll slowly. One second of jitter on a 60 minute timer is
	 * irrelevant, and a slow loop keeps us out of the flight stack's way. */
	while (!should_exit()) {

		updateParams();

		if (_param_dsan_en.get() != 0) {
			update_state();
		}

		px4_usleep(1000000);
	}
}

void
DataSanitizer::update_state()
{
	failsafe_flags_s failsafe_flags{};
	vehicle_status_s vehicle_status{};

	_failsafe_flags_sub.copy(&failsafe_flags);
	_vehicle_status_sub.copy(&vehicle_status);

	const bool gcs_lost = failsafe_flags.gcs_connection_lost;
	const bool in_rtl   = (vehicle_status.nav_state == vehicle_status_s::NAVIGATION_STATE_AUTO_RTL);

	switch (_state) {

	case State::IDLE: {
			/* Trigger on the combination of "GCS link lost" AND
			 * "currently in automatic Return". That discriminates a
			 * datalink-loss RTL from an RTL caused by low battery,
			 * geofence, max flight time, or the pilot.
			 *
			 * NOTE: this requires NAV_DLL_ACT = 2 (Return) and the
			 * current flight mode not to be excluded by
			 * COM_DLL_EXCEPT. With COM_DLL_EXCEPT bit 0 set, a
			 * mission flight never enters RTL on link loss and this
			 * module never arms. */
			if (gcs_lost && in_rtl) {
				_timer_start = hrt_absolute_time();
				_trigger_lost_counter = vehicle_status.gcs_connection_lost_counter;
				_state = State::ARMED_TIMER;

				announce("countdown started: %d min", (int)_param_dsan_delay.get());
			}

			break;
		}

	case State::ARMED_TIMER: {
			/* Link restored -> cancel, if configured. The
			 * link-restored edge is produced by the failsafe state
			 * machine after COM_DL_REG_T seconds of healthy link, so
			 * do not add another debounce on top of it. */
			if (_param_dsan_cancel.get() != 0 && !gcs_lost) {
				_state = State::IDLE;
				announce("datalink restored, countdown cancelled");
				break;
			}

			const hrt_abstime elapsed = hrt_elapsed_time(&_timer_start);
			const hrt_abstime limit = (hrt_abstime)_param_dsan_delay.get() * 60_s;

			if (elapsed >= limit) {
				_state = State::WIPING;
			}

			break;
		}

	case State::WIPING: {
			announce("sanitization starting%s", dry_run() ? " (DRY RUN)" : "");

			/* The logger holds open file handles under /fs/microsd/log.
			 * Stop it and give it a moment to close them. */
			if (!dry_run()) {
				stop_logger();
				px4_usleep(500000);
			}

			/* Key region first: after this the logs are unrecoverable
			 * even if everything below is interrupted. */
			if (scope_has(0)) { wipe_log_directory(); }

			if (scope_has(1)) { wipe_dataman(); }

			if (scope_has(2)) { wipe_other_sd_files(); }

			record_audit_event();

			/* Phase 2. Slow, best-effort, destroys the filesystem.
			 * Runs last on purpose. */
			if (scope_has(3)) { raw_overwrite_blockdev(); }

			_state = State::DONE;
			announce("sanitization complete");
			break;
		}

	case State::DONE:
	default:
		break;
	}
}

/*--------------------------------------------------------------------------
 * Step 1: flight logs
 *------------------------------------------------------------------------*/
bool
DataSanitizer::wipe_log_directory()
{
	DIR *session_dir = opendir(LOG_DIR);

	if (session_dir == nullptr) {
		PX4_WARN("cannot open %s", LOG_DIR);
		return false;
	}

	struct dirent *session_ent;
	bool ok = true;

	/* PX4 stores logs as /fs/microsd/log/<date>/<file>. Walk one level of
	 * subdirectories; the layout is fixed, so no general recursion is
	 * needed here (NuttX stacks are small). */
	while ((session_ent = readdir(session_dir)) != nullptr) {

		if (session_ent->d_name[0] == '.') { continue; }

		char sub_path[80];
		snprintf(sub_path, sizeof(sub_path), "%s/%s", LOG_DIR, session_ent->d_name);

		DIR *files = opendir(sub_path);

		if (files == nullptr) {
			/* A file directly under log/ rather than a subdirectory. */
			ok &= overwrite_and_unlink(sub_path);
			continue;
		}

		struct dirent *file_ent;

		while ((file_ent = readdir(files)) != nullptr) {

			if (file_ent->d_name[0] == '.') { continue; }

			char file_path[160];
			snprintf(file_path, sizeof(file_path), "%s/%s", sub_path, file_ent->d_name);

			const char *ext = strrchr(file_ent->d_name, '.');

			if (ext != nullptr && strcmp(ext, ".ulge") == 0) {
				/* Encrypted: destroying the wrapped key is
				 * sufficient and costs a few hundred bytes. */
				ok &= wipe_ulge_key_region(file_path);
			}

			ok &= overwrite_and_unlink(file_path);
		}

		closedir(files);

		if (!dry_run()) { rmdir(sub_path); }
	}

	closedir(session_dir);
	return ok;
}

bool
DataSanitizer::wipe_ulge_key_region(const char *path)
{
	if (dry_run()) {
		PX4_INFO("[dry run] would destroy key region of %s", path);
		return true;
	}

	int fd = open(path, O_RDWR);

	if (fd < 0) {
		PX4_WARN("open failed: %s", path);
		return false;
	}

	uint8_t header[ULGE_HEADER_LEN];
	size_t wipe_len = ULGE_FALLBACK_LEN;

	if (read(fd, header, sizeof(header)) == (ssize_t)sizeof(header)) {
		const uint16_t key_size =
			(uint16_t)header[ULGE_KEYSIZE_OFF] |
			((uint16_t)header[ULGE_KEYSIZE_OFF + 1] << 8);
		const uint16_t nonce_size =
			(uint16_t)header[ULGE_NONCESIZE_OFF] |
			((uint16_t)header[ULGE_NONCESIZE_OFF + 1] << 8);

		/* Sanity-check against absurd values from a corrupt header. */
		if (key_size <= 512 && nonce_size <= 64) {
			wipe_len = ULGE_HEADER_LEN + key_size + nonce_size;
		}
	}

	lseek(fd, 0, SEEK_SET);

	uint8_t zeros[64];
	memset(zeros, 0, sizeof(zeros));

	size_t written = 0;

	while (written < wipe_len) {
		const size_t n = (wipe_len - written > sizeof(zeros)) ? sizeof(zeros) : (wipe_len - written);
		const ssize_t w = write(fd, zeros, n);

		if (w <= 0) { break; }

		written += (size_t)w;
	}

	fsync(fd);
	close(fd);

	PX4_INFO("key region destroyed (%u B): %s", (unsigned)written, path);
	return written == wipe_len;
}

/*--------------------------------------------------------------------------
 * Step 2: mission / geofence / rally
 *------------------------------------------------------------------------*/
bool
DataSanitizer::wipe_dataman()
{
	/* The dataman store is small (tens of kB), so a full overwrite is cheap.
	 * If SYS_DM_BACKEND is set to RAM there is no file to wipe, which is
	 * itself a valid configuration for this requirement. */
	struct stat st;

	if (stat(DATAMAN_FILE, &st) != 0) {
		PX4_INFO("no dataman file (RAM backend?)");
		return true;
	}

	return overwrite_and_unlink(DATAMAN_FILE);
}

/*--------------------------------------------------------------------------
 * Step 3: everything else on the card
 *------------------------------------------------------------------------*/
bool
DataSanitizer::wipe_other_sd_files()
{
	/* Iterative one-level-deep sweep. Deliberately not recursive: NuttX
	 * task stacks are small and an attacker-influenced directory depth is
	 * not something to blow the stack on. */
	DIR *root = opendir(SD_ROOT);

	if (root == nullptr) { return false; }

	struct dirent *ent;
	bool ok = true;

	while ((ent = readdir(root)) != nullptr) {

		if (ent->d_name[0] == '.') { continue; }

		/* log/ and dataman are handled above. */
		if (strcmp(ent->d_name, "log") == 0)     { continue; }

		if (strcmp(ent->d_name, "dataman") == 0) { continue; }

		char path[96];
		snprintf(path, sizeof(path), "%s/%s", SD_ROOT, ent->d_name);

		struct stat st;

		if (stat(path, &st) != 0) { continue; }

		if (S_ISREG(st.st_mode)) {
			ok &= overwrite_and_unlink(path);
			continue;
		}

		if (!S_ISDIR(st.st_mode)) { continue; }

		DIR *sub = opendir(path);

		if (sub == nullptr) { continue; }

		struct dirent *sub_ent;

		while ((sub_ent = readdir(sub)) != nullptr) {

			if (sub_ent->d_name[0] == '.') { continue; }

			char sub_path[192];
			snprintf(sub_path, sizeof(sub_path), "%s/%s", path, sub_ent->d_name);

			struct stat sub_st;

			if (stat(sub_path, &sub_st) == 0 && S_ISREG(sub_st.st_mode)) {
				ok &= overwrite_and_unlink(sub_path);
			}
		}

		closedir(sub);
	}

	closedir(root);
	return ok;
}

/*--------------------------------------------------------------------------
 * Phase 2: raw block device overwrite
 *------------------------------------------------------------------------*/
bool
DataSanitizer::raw_overwrite_blockdev()
{
	if (dry_run()) {
		PX4_INFO("[dry run] would raw-overwrite %s", SD_BLOCKDEV);
		return true;
	}

	/* WARNING: destroys the filesystem. The card must be reformatted before
	 * the vehicle can log again.
	 *
	 * WARNING: at the few MB/s this hardware sustains, a 32 GB card does
	 * NOT finish inside a 60 minute budget. Size the card to what the
	 * mission actually needs.
	 *
	 * BOARD NOTE: verify the node name with `ls /dev` on the target. It is
	 * /dev/mmcsd0 on FMU-v5; confirm again when moving to FMU-v6X-RT. */
	int fd = open(SD_BLOCKDEV, O_WRONLY);

	if (fd < 0) {
		PX4_ERR("cannot open block device %s", SD_BLOCKDEV);
		return false;
	}

	uint8_t *chunk = (uint8_t *)malloc(RAW_CHUNK_BYTES);

	if (chunk == nullptr) {
		close(fd);
		PX4_ERR("chunk alloc failed");
		return false;
	}

	memset(chunk, 0, RAW_CHUNK_BYTES);

	uint64_t total = 0;

	while (!should_exit()) {
		const ssize_t w = write(fd, chunk, RAW_CHUNK_BYTES);

		if (w <= 0) { break; }	/* end of device or error */

		total += (uint64_t)w;

		/* Yield so the flight stack keeps the bus and the CPU. */
		px4_usleep(RAW_YIELD_US);
	}

	free(chunk);
	fsync(fd);
	close(fd);

	PX4_INFO("raw overwrite finished: %llu bytes", (unsigned long long)total);
	return true;
}

/*--------------------------------------------------------------------------
 * helpers
 *------------------------------------------------------------------------*/
bool
DataSanitizer::overwrite_and_unlink(const char *path)
{
	if (dry_run()) {
		PX4_INFO("[dry run] would destroy %s", path);
		return true;
	}

	struct stat st;

	if (stat(path, &st) != 0) { return false; }

	int fd = open(path, O_WRONLY);

	if (fd >= 0) {
		shred_file_contents(fd, st.st_size);
		fsync(fd);
		close(fd);
	}

	if (unlink(path) != 0) {
		PX4_WARN("unlink failed: %s", path);
		return false;
	}

	return true;
}

bool
DataSanitizer::shred_file_contents(int fd, off_t len)
{
	uint8_t buf[512];
	memset(buf, 0, sizeof(buf));

	off_t done = 0;

	while (done < len && !should_exit()) {
		const size_t n = ((len - done) > (off_t)sizeof(buf)) ? sizeof(buf) : (size_t)(len - done);
		const ssize_t w = write(fd, buf, n);

		if (w <= 0) { return false; }

		done += w;

		/* Yield every 64 kB so a large log does not monopolise the SDIO
		 * bus while the vehicle may still be flying. */
		if ((done % (64 * 1024)) == 0) { px4_usleep(1000); }
	}

	return done == len;
}

void
DataSanitizer::stop_logger()
{
	/* VEHICLE_CMD_LOGGING_STOP only tears down the MAVLink backend
	 * (Logger::handle_vehicle_command_update), so send it for completeness
	 * and then stop the module itself to close the SD file handles. */
	vehicle_command_s cmd{};
	cmd.command = vehicle_command_s::VEHICLE_CMD_LOGGING_STOP;
	cmd.target_system = 1;
	cmd.target_component = 1;
	cmd.timestamp = hrt_absolute_time();
	_vehicle_command_pub.publish(cmd);

	/* Held in a pointer variable rather than testing the symbol directly,
	 * so -Waddress has nothing to complain about under -Werror. */
	int (*logger_entry)(int, char **) = logger_main;

	if (logger_entry != nullptr) {
		const char *argv[] = {"logger", "stop", nullptr};
		logger_entry(2, (char **)argv);
	}
}

void
DataSanitizer::record_audit_event()
{
	/* Parameters live in FRAM, not on the SD card, so this audit record
	 * survives the card being erased. It is also why calibration is
	 * untouched by everything above. */
	int32_t count = 0;
	param_t h_cnt = param_find("DSAN_WIPE_CNT");
	param_t h_ts  = param_find("DSAN_WIPE_TS");

	if (h_cnt != PARAM_INVALID) {
		param_get(h_cnt, &count);
		count++;

		if (!dry_run()) { param_set_no_notification(h_cnt, &count); }
	}

	int32_t utc_sec = 0;
	sensor_gps_s gps{};

	if (_gps_sub.copy(&gps) && gps.time_utc_usec > 0) {
		utc_sec = (int32_t)(gps.time_utc_usec / 1000000ULL);
	}

	if (h_ts != PARAM_INVALID && !dry_run()) {
		param_set_no_notification(h_ts, &utc_sec);
	}

	if (!dry_run()) {
		param_notify_changes();
		param_save_default(true);
	}

	PX4_INFO("audit record: count=%d utc=%d", (int)count, (int)utc_sec);
}

void
DataSanitizer::announce(const char *fmt, ...)
{
	char msg[128];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);

	PX4_INFO("%s", msg);
	/* TODO: also emit mavlink_log_critical() so the event reaches the GCS
	 * while the link is up. Keep the text free of any mission detail. */
}

/*--------------------------------------------------------------------------
 * ModuleBase plumbing
 *------------------------------------------------------------------------*/
int
DataSanitizer::task_spawn(int argc, char *argv[])
{
	/* Own task at reduced priority: this module does blocking file I/O and
	 * must never run on a work queue shared with the flight stack.
	 *
	 * Stack sizing: the deepest path is
	 *   run -> update_state -> wipe_* -> overwrite_and_unlink
	 *       -> shred_file_contents (512 B buffer)
	 * plus whatever the NuttX FAT layer uses on the caller's stack. 2 kB
	 * was too tight for that; 4 kB leaves headroom. */
	_task_id = px4_task_spawn_cmd("data_sanitizer",
				      SCHED_DEFAULT,
				      SCHED_PRIORITY_DEFAULT - 30,
				      4000,
				      (px4_main_t)&run_trampoline,
				      (char *const *)argv);

	if (_task_id < 0) {
		_task_id = -1;
		return -errno;
	}

	return 0;
}

DataSanitizer *
DataSanitizer::instantiate(int argc, char *argv[])
{
	return new DataSanitizer();
}

int
DataSanitizer::custom_command(int argc, char *argv[])
{
	/* Deliberately NOT providing a "wipe now" command. A shell-triggered
	 * destructive command is too easy to fire by accident during
	 * integration. Test with DSAN_DELAY = 1 and DSAN_DRYRUN = 1. */
	return print_usage("unknown command");
}

int
DataSanitizer::print_status()
{
	static const char *const state_str[] = {"IDLE", "ARMED_TIMER", "WIPING", "DONE"};

	PX4_INFO("state:    %s", state_str[(uint8_t)_state]);
	PX4_INFO("enabled:  %d", (int)_param_dsan_en.get());
	PX4_INFO("dry run:  %d", (int)_param_dsan_dryrun.get());
	PX4_INFO("scope:    0x%02x", (unsigned)_param_dsan_scope.get());

	if (_state == State::ARMED_TIMER) {
		PX4_INFO("armed by GCS link-loss event #%u", (unsigned)_trigger_lost_counter);

		const int64_t remaining_s =
			((int64_t)_param_dsan_delay.get() * 60) -
			(int64_t)(hrt_elapsed_time(&_timer_start) / 1000000ULL);
		PX4_INFO("remaining: %lld s", (long long)remaining_s);
	}

	return 0;
}

int
DataSanitizer::print_usage(const char *reason)
{
	if (reason) { PX4_WARN("%s\n", reason); }

	PRINT_MODULE_DESCRIPTION(
		R"DESCR_STR(
### Description
Anti-capture data sanitization.

Starts a countdown when loss of the GCS datalink puts the vehicle into
automatic Return. If the vehicle is not powered down before the countdown
expires, flight logs and mission data on the SD card are destroyed.
Parameters and calibration (FRAM) are not touched.

Requires NAV_DLL_ACT = 2 and a COM_DLL_EXCEPT that does not exclude the
flight mode in use. Always validate with DSAN_DRYRUN = 1 first.
)DESCR_STR");

	PRINT_MODULE_USAGE_NAME("data_sanitizer", "system");
	PRINT_MODULE_USAGE_COMMAND("start");
	PRINT_MODULE_USAGE_DEFAULT_COMMANDS();

	return 0;
}

extern "C" __EXPORT int data_sanitizer_main(int argc, char *argv[])
{
	return DataSanitizer::main(argc, argv);
}
