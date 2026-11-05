/****************************************************************************
 * DataSanitizer.hpp
 *
 * Anti-capture data sanitization.
 *
 * Requirement: when loss of the GCS datalink (COM_DL_LOSS_T) puts the vehicle
 * into automatic Return (NAV_DLL_ACT = Return), start a countdown. If the
 * aircraft is not powered down within DSAN_DELAY minutes, destroy flight logs
 * and mission data on the SD card.
 *
 * Parameters and calibration live in FRAM (/fs/mtd_params) on both FMU-v5 and
 * FMU-v6X-RT and are deliberately left untouched, which is what satisfies the
 * "retain parameters and calibration" part of the requirement.
 *
 * BOARD PORTABILITY: nothing here is STM32-specific. The only board-dependent
 * assumption is the SD block device node (SD_BLOCKDEV), which is only used by
 * the optional Phase 2 raw overwrite. Verify it with `ls /dev` when moving to
 * FMU-v6X-RT.
 ****************************************************************************/

#pragma once

#include <px4_platform_common/module.h>
#include <px4_platform_common/module_params.h>
#include <px4_platform_common/px4_config.h>
#include <px4_platform_common/posix.h>

#include <drivers/drv_hrt.h>

#include <uORB/Subscription.hpp>
#include <uORB/Publication.hpp>
#include <uORB/topics/failsafe_flags.h>
#include <uORB/topics/vehicle_status.h>
#include <uORB/topics/vehicle_command.h>
#include <uORB/topics/sensor_gps.h>

class DataSanitizer : public ModuleBase<DataSanitizer>, public ModuleParams
{
public:
	DataSanitizer();
	~DataSanitizer() override = default;

	/** @see ModuleBase */
	static int task_spawn(int argc, char *argv[]);
	static DataSanitizer *instantiate(int argc, char *argv[]);
	static int custom_command(int argc, char *argv[]);
	static int print_usage(const char *reason = nullptr);

	/** @see ModuleBase */
	void run() override;
	int print_status() override;

private:

	enum class State : uint8_t {
		IDLE = 0,	///< nothing pending
		ARMED_TIMER,	///< datalink-loss RTL seen, countdown running
		WIPING,		///< sanitization in progress
		DONE		///< complete; terminal until reboot
	};

	static constexpr const char *LOG_DIR      = "/fs/microsd/log";
	static constexpr const char *DATAMAN_FILE = "/fs/microsd/dataman";
	static constexpr const char *SD_ROOT      = "/fs/microsd";
	static constexpr const char *SD_BLOCKDEV  = "/dev/mmcsd0";

	/* ULog encryption container (.ulge), PX4 v1.16.
	 * Header is 22 bytes; bytes 18..19 hold key_size and 20..21 hold
	 * nonce_size, both little-endian uint16. The wrapped symmetric key and
	 * the nonce follow immediately, then the encrypted log data. Destroying
	 * the first (22 + key_size + nonce_size) bytes makes the log
	 * undecryptable without having to rewrite the bulk of the file. */
	static constexpr size_t ULGE_HEADER_LEN    = 22;
	static constexpr size_t ULGE_KEYSIZE_OFF   = 18;
	static constexpr size_t ULGE_NONCESIZE_OFF = 20;
	/* Fallback when the header cannot be parsed: wipe a generous prefix.
	 * RSA2048-wrapped key is 256 B, XChaCha20 nonce is 24 B. */
	static constexpr size_t ULGE_FALLBACK_LEN  = 1024;

	/* Phase 2 raw overwrite: chunk size and inter-chunk yield. Keep the
	 * chunk small and yield between writes so the SDIO bus and the CPU stay
	 * available to the flight stack. */
	static constexpr size_t RAW_CHUNK_BYTES = 32 * 1024;
	static constexpr unsigned RAW_YIELD_US  = 2000;

	void update_state();

	/* --- sanitization steps, in order of importance --- */
	bool wipe_log_directory();		///< scope bit 0
	bool wipe_dataman();			///< scope bit 1
	bool wipe_other_sd_files();		///< scope bit 2
	bool raw_overwrite_blockdev();		///< scope bit 3 (slow)

	bool wipe_ulge_key_region(const char *path);
	bool overwrite_and_unlink(const char *path);
	bool shred_file_contents(int fd, off_t len);

	void stop_logger();
	void record_audit_event();
	void announce(const char *fmt, ...);

	bool dry_run() const { return _param_dsan_dryrun.get() != 0; }
	bool scope_has(uint8_t bit) const { return (_param_dsan_scope.get() & (1 << bit)) != 0; }

	State _state{State::IDLE};
	hrt_abstime _timer_start{0};
	uint8_t _trigger_lost_counter{0};

	uORB::Subscription _failsafe_flags_sub{ORB_ID(failsafe_flags)};
	uORB::Subscription _vehicle_status_sub{ORB_ID(vehicle_status)};
	uORB::Subscription _gps_sub{ORB_ID(vehicle_gps_position)};
	uORB::Publication<vehicle_command_s> _vehicle_command_pub{ORB_ID(vehicle_command)};

	DEFINE_PARAMETERS(
		(ParamInt<px4::params::DSAN_EN>)     _param_dsan_en,
		(ParamInt<px4::params::DSAN_DELAY>)  _param_dsan_delay,
		(ParamInt<px4::params::DSAN_CANCEL>) _param_dsan_cancel,
		(ParamInt<px4::params::DSAN_SCOPE>)  _param_dsan_scope,
		(ParamInt<px4::params::DSAN_DRYRUN>) _param_dsan_dryrun
	)
};
