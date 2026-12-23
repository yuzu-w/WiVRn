/*
 * WiVRn VR streaming
 * Copyright (C) 2026  WiVRn contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "external_depth.h"

#include "os/os_time.h"
#include "util/u_logging.h"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

static_assert(std::endian::native == std::endian::little, "external depth IPC requires little endian");

namespace wivrn
{

external_depth_receiver::external_depth_receiver(const config & cfg_) :
        cfg(cfg_)
{
	if (cfg.shm_path.empty())
		throw std::invalid_argument("external_depth_receiver: empty shm_path");

	shm_fd = open(cfg.shm_path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (shm_fd < 0)
		throw std::system_error(errno, std::generic_category(), "open " + cfg.shm_path);

	struct stat st{};
	if (fstat(shm_fd, &st) != 0 or not S_ISREG(st.st_mode) or st.st_uid != getuid())
	{
		close(shm_fd);
		shm_fd = -1;
		throw std::runtime_error("external_depth_receiver: untrusted SHM file " + cfg.shm_path);
	}

	if (flock(shm_fd, LOCK_EX | LOCK_NB) != 0)
	{
		int err = errno;
		close(shm_fd);
		shm_fd = -1;
		throw std::system_error(err, std::generic_category(), "flock " + cfg.shm_path);
	}

	constexpr off_t expected_size = static_cast<off_t>(sizeof(ext_depth_ipc::external_depth_shm));
	if (st.st_size != expected_size and ftruncate(shm_fd, expected_size) != 0)
	{
		int err = errno;
		close(shm_fd);
		shm_fd = -1;
		throw std::system_error(err, std::generic_category(), "ftruncate " + cfg.shm_path);
	}

	void * addr = mmap(nullptr, sizeof(ext_depth_ipc::external_depth_shm), PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
	if (addr == MAP_FAILED)
	{
		int err = errno;
		close(shm_fd);
		shm_fd = -1;
		throw std::system_error(err, std::generic_category(), "mmap " + cfg.shm_path);
	}
	shm = static_cast<ext_depth_ipc::external_depth_shm *>(addr);

	// Initialize server control block without clobbering producer header if already present.
	std::memset(&shm->server, 0, sizeof(shm->server));
	shm->server.magic = ext_depth_ipc::kShmMagic;
	shm->server.version = ext_depth_ipc::kShmVersion;
	shm->server.total_size = static_cast<uint32_t>(sizeof(ext_depth_ipc::external_depth_shm));
	shm->server.requested_width = std::clamp<uint16_t>(cfg.requested_width, spacewarp_min_depth_dim, ext_depth_ipc::kMaxDim) & ~1u;
	shm->server.requested_height = std::clamp<uint16_t>(cfg.requested_height, spacewarp_min_depth_dim, ext_depth_ipc::kMaxDim) & ~1u;
	shm->server.requested_format = static_cast<uint8_t>(cfg.requested_format);
	shm->server.requested_precision = std::clamp(cfg.requested_precision, spacewarp_min_precision_bits, spacewarp_max_precision_bits);
	shm->server.active_fps_divider = 1;
	shm->server.mv_capabilities = ext_depth_ipc::kMvAbsoluteXY;
	shm->server.server_pid = static_cast<uint32_t>(getpid());
	__atomic_store_n(&shm->server.server_active, 1u, __ATOMIC_RELEASE);

	// Snapshot any pre-existing producer sequence so stale pre-session frames are skipped.
	if (__atomic_load_n(&shm->producer.producer_magic, __ATOMIC_ACQUIRE) == ext_depth_ipc::kShmMagic and
	    __atomic_load_n(&shm->producer.producer_version, __ATOMIC_ACQUIRE) == ext_depth_ipc::kShmVersion)
	{
		last_consumed_seq = __atomic_load_n(&shm->producer.latest_frame_seq, __ATOMIC_ACQUIRE);
		last_producer_pid = __atomic_load_n(&shm->producer.producer_pid, __ATOMIC_ACQUIRE);
	}

	if (cfg.udp_port > 0)
	{
		udp_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
		if (udp_fd < 0)
		{
			U_LOG_W("External depth UDP notify disabled: socket failed (%s), continuing in SHM-only mode", std::strerror(errno));
		}
		else
		{
			sockaddr_in sock_addr{};
			sock_addr.sin_family = AF_INET;
			sock_addr.sin_port = htons(static_cast<uint16_t>(cfg.udp_port));
			sock_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			if (bind(udp_fd, reinterpret_cast<sockaddr *>(&sock_addr), sizeof(sock_addr)) < 0)
			{
				U_LOG_W("External depth UDP bind 127.0.0.1:%d failed (%s), continuing in SHM-only mode",
				        cfg.udp_port,
				        std::strerror(errno));
				close(udp_fd);
				udp_fd = -1;
			}
			else
			{
				udp_thread = std::jthread([this](std::stop_token stop) { run_udp(stop); });
			}
		}
	}

	U_LOG_I("External depth receiver active: shm=%s (%ux%u, %u-bit), udp=%d, max_age=%ldms, timeout=%ldms",
	        cfg.shm_path.c_str(),
	        shm->server.requested_width,
	        shm->server.requested_height,
	        shm->server.requested_precision,
	        udp_fd >= 0 ? cfg.udp_port : 0,
	        long(cfg.max_frame_age.count()),
	        long(cfg.timeout.count()));
}

external_depth_receiver::~external_depth_receiver()
{
	{
		std::lock_guard lk(udp_cv_mutex);
		udp_stopping = true;
	}
	udp_cv.notify_all();
	if (udp_thread.joinable())
	{
		udp_thread.request_stop();
		udp_thread.join();
	}
	if (udp_fd >= 0)
	{
		close(udp_fd);
		udp_fd = -1;
	}
	if (shm)
	{
		__atomic_store_n(&shm->server.server_active, 0u, __ATOMIC_RELEASE);
		munmap(shm, sizeof(ext_depth_ipc::external_depth_shm));
		shm = nullptr;
	}
	if (shm_fd >= 0)
	{
		close(shm_fd);
		shm_fd = -1;
	}
}

void external_depth_receiver::update_server_state(uint64_t server_frame_id, int64_t monotonic_ns, uint8_t fps_divider) noexcept
{
	if (not shm)
		return;

	__atomic_store_n(&shm->server.active_fps_divider, fps_divider, __ATOMIC_RELAXED);
	__atomic_store_n(&shm->server.server_monotonic_ns, monotonic_ns, __ATOMIC_RELAXED);
	__atomic_store_n(&shm->server.server_frame_id, server_frame_id, __ATOMIC_RELEASE);
}

void external_depth_receiver::publish_app_frame(int64_t predicted_display_time_ns) noexcept
{
	if (not shm)
		return;
	__atomic_store_n(&shm->server.app_display_time_ns, predicted_display_time_ns, __ATOMIC_RELEASE);
	diag_app_frames.fetch_add(1, std::memory_order_relaxed);
}

void external_depth_receiver::record_pairing(pairing_outcome outcome, int64_t delay_ns) noexcept
{
	switch (outcome)
	{
		case pairing_outcome::matched: {
			const size_t b = delay_ns < 1'000'000 ? 0 : delay_ns < 2'500'000 ? 1
			                                     : delay_ns < 5'000'000     ? 2
			                                     : delay_ns < 10'000'000    ? 3
			                                                                : 4;
			diag_pair_delay[b].fetch_add(1, std::memory_order_relaxed);
			break;
		}
		case pairing_outcome::late:
			diag_pair_late.fetch_add(1, std::memory_order_relaxed);
			break;
		case pairing_outcome::overwritten:
			diag_pair_overwritten.fetch_add(1, std::memory_order_relaxed);
			break;
		case pairing_outcome::other:
			diag_pair_other.fetch_add(1, std::memory_order_relaxed);
			break;
	}
}

external_depth_receiver::acquire_status external_depth_receiver::check_timeout(int64_t now_ns)
{
	const int64_t timeout_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(cfg.timeout).count();
	if (producer_active and last_valid_rx_ns > 0 and (now_ns - last_valid_rx_ns) >= timeout_ns)
	{
		U_LOG_I("External depth: timed out after %ld ms, disabling external depth until producer resumes",
		        long((now_ns - last_valid_rx_ns) / 1'000'000));
		producer_active = false;
		return acquire_status::timed_out;
	}
	return producer_active ? acquire_status::no_new_frame : acquire_status::no_producer;
}

external_depth_receiver::acquire_status external_depth_receiver::reject_frame(int64_t now_ns)
{
	++rejected_count;
	const int64_t timeout_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(cfg.timeout).count();
	if (producer_active and last_valid_rx_ns > 0 and (now_ns - last_valid_rx_ns) >= timeout_ns)
	{
		U_LOG_I("External depth: timed out after %ld ms on rejected frames, disabling external depth until producer resumes",
		        long((now_ns - last_valid_rx_ns) / 1'000'000));
		producer_active = false;
		return acquire_status::timed_out;
	}
	return acquire_status::stale_or_torn;
}

bool external_depth_receiver::check_producer(int64_t now_ns, uint64_t & latest_seq, acquire_status & st)
{
	const int64_t timeout_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(cfg.timeout).count();
	const uint32_t prod_magic = __atomic_load_n(&shm->producer.producer_magic, __ATOMIC_ACQUIRE);
	const uint32_t prod_ver = __atomic_load_n(&shm->producer.producer_version, __ATOMIC_ACQUIRE);
	if (prod_magic != ext_depth_ipc::kShmMagic or prod_ver != ext_depth_ipc::kShmVersion)
	{
		st = check_timeout(now_ns);
		return false;
	}

	latest_seq = __atomic_load_n(&shm->producer.latest_frame_seq, __ATOMIC_ACQUIRE);
	const uint64_t prod_pid = __atomic_load_n(&shm->producer.producer_pid, __ATOMIC_ACQUIRE);
	if (latest_seq == 0)
	{
		st = check_timeout(now_ns);
		return false;
	}

	// Handle producer restart cleanly (PID change or sequence wrap/reset after timeout).
	if (prod_pid != 0 and last_producer_pid != 0 and prod_pid != last_producer_pid)
	{
		last_producer_pid = prod_pid;
		last_consumed_seq = 0;
		force_discontinuity_next = true;
		tagged_seen = false;
	}
	else if (latest_seq < last_consumed_seq)
	{
		if (not producer_active or (now_ns - last_valid_rx_ns) >= timeout_ns)
		{
			last_consumed_seq = 0;
			producer_active = false;
			force_discontinuity_next = true;
		}
		else
		{
			st = check_timeout(now_ns);
			return false;
		}
	}
	if (last_producer_pid == 0 and prod_pid != 0)
		last_producer_pid = prod_pid;
	return true;
}

external_depth_receiver::acquire_status external_depth_receiver::copy_slot(
        uint32_t s,
        uint32_t s1,
        const ext_depth_ipc::depth_slot_header_t & hdr,
        int64_t now_ns,
        acquired_frame & out)
{
	const bool is_discontinuity_only =
	        (hdr.flags & ext_depth_ipc::slot_flag_discontinuity) != 0 and hdr.payload_bytes == 0;

	bool mv_valid = false;
	std::array<std::array<uint16_t, 4>, 2> mv_bbox{};
	if (not is_discontinuity_only)
	{
		if ((hdr.flags & ext_depth_ipc::slot_flag_valid) == 0)
			return reject_frame(now_ns);
		if (hdr.width < spacewarp_min_depth_dim or hdr.width > ext_depth_ipc::kMaxDim or (hdr.width & 1u) != 0 or
		    hdr.height < spacewarp_min_depth_dim or hdr.height > ext_depth_ipc::kMaxDim)
			return reject_frame(now_ns);
		const uint32_t expected_bytes = static_cast<uint32_t>(hdr.width) * hdr.height * 2u * sizeof(uint16_t);
		if (hdr.payload_bytes != expected_bytes)
			return reject_frame(now_ns);
		if (hdr.precision_bits < spacewarp_min_precision_bits or hdr.precision_bits > spacewarp_max_precision_bits)
			return reject_frame(now_ns);
		if (hdr.depth_format > static_cast<uint8_t>(spacewarp_depth_format::d16_log_depth))
			return reject_frame(now_ns);
		for (size_t v = 0; v < 2; ++v)
		{
			if (not std::isfinite(hdr.near_z[v]) or not std::isfinite(hdr.far_z[v]) or
			    hdr.near_z[v] <= 0.0f or hdr.far_z[v] <= hdr.near_z[v])
				return reject_frame(now_ns);
		}

		out.pixels.resize(expected_bytes / sizeof(uint16_t));
		std::memcpy(out.pixels.data(), shm->slots[s].pixels, expected_bytes);

		out.mv_pixels.clear();
		if ((hdr.flags & ext_depth_ipc::slot_flag_has_residual_mv) != 0 and
		    (hdr.mv_flags & ~ext_depth_ipc::kMvAbsoluteXY) == 0 and
		    hdr.mv_width >= spacewarp_min_depth_dim and hdr.mv_width <= ext_depth_ipc::kMaxDim and
		    hdr.mv_height >= spacewarp_min_depth_dim and hdr.mv_height <= ext_depth_ipc::kMaxDim and
		    std::isfinite(hdr.mv_max_abs_ndc) and hdr.mv_max_abs_ndc > 0.0f and hdr.mv_max_abs_ndc <= 16.0f)
		{
			for (size_t e = 0; e < 2; ++e)
			{
				if (hdr.mv_bbox[e][0] < hdr.mv_bbox[e][2] and hdr.mv_bbox[e][1] < hdr.mv_bbox[e][3])
					mv_bbox[e] = {hdr.mv_bbox[e][0], hdr.mv_bbox[e][1], hdr.mv_bbox[e][2], hdr.mv_bbox[e][3]};
				else
					mv_bbox[e] = {0, 0, 0, 0};
			}
			size_t expected_mv_samples = 0;
			if (spacewarp_validate_mv_bboxes(mv_bbox, hdr.mv_width, hdr.mv_height, expected_mv_samples) and
			    expected_mv_samples > 0 and
			    expected_mv_samples <= ext_depth_ipc::kMaxMvSamples * 2u and
			    hdr.mv_payload_bytes == expected_mv_samples * sizeof(int16_t))
			{
				out.mv_pixels.resize(expected_mv_samples);
				std::memcpy(out.mv_pixels.data(), shm->slots[s].mv_pixels, hdr.mv_payload_bytes);
				mv_valid = true;
			}
		}
	}
	else
	{
		out.pixels.clear();
		out.mv_pixels.clear();
	}

	// CRITICAL seqlock fence: prevent header/pixel/MV loads above from sinking past closing s2 load.
	std::atomic_thread_fence(std::memory_order_acquire);
	const uint32_t s2 = __atomic_load_n(&shm->slots[s].hdr.state_seq, __ATOMIC_RELAXED);
	if (s1 != s2)
	{
		out.pixels.clear();
		out.mv_pixels.clear();
		return reject_frame(now_ns);
	}

	out.producer_frame_seq = hdr.frame_seq;
	out.width = hdr.width;
	out.height = hdr.height;
	out.near_z = {hdr.near_z[0], hdr.near_z[1]};
	out.far_z = {hdr.far_z[0], hdr.far_z[1]};
	out.depth_format = static_cast<spacewarp_depth_format>(hdr.depth_format);
	out.precision_bits = hdr.precision_bits;
	out.discontinuity_only = is_discontinuity_only;
	out.has_camera_pose = false;
	out.view_matrix = {};
	out.pose_flags = 0;
	out.ipd_world = 0.0f;
	out.has_detected_clip_z = false;
	out.detected_near_z = {};
	out.detected_far_z = {};
	if (not is_discontinuity_only and (hdr.flags & ext_depth_ipc::slot_flag_camera_pose))
	{
		bool pose_finite = std::isfinite(hdr.ipd_world) and hdr.ipd_world > 0.0f;
		for (size_t e = 0; e < 2 and pose_finite; ++e)
			for (size_t k = 0; k < 12; ++k)
				if (not std::isfinite(hdr.view_matrix[e][k]))
				{
					pose_finite = false;
					break;
				}
		if (pose_finite)
		{
			for (size_t e = 0; e < 2; ++e)
				for (size_t k = 0; k < 12; ++k)
					out.view_matrix[e][k] = hdr.view_matrix[e][k];
			out.pose_flags = hdr.pose_flags;
			out.ipd_world = hdr.ipd_world;
			out.has_camera_pose = true;
		}
	}
	if (not is_discontinuity_only and (hdr.flags & ext_depth_ipc::slot_flag_detected_clip_z))
	{
		const bool infinite_far = (hdr.flags & ext_depth_ipc::slot_flag_infinite_far) != 0;
		bool clip_valid = true;
		for (size_t v = 0; v < 2; ++v)
		{
			const bool far_ok = (infinite_far and hdr.detected_far_z[v] == 0.0f) or
			                    (hdr.detected_far_z[v] > hdr.detected_near_z[v]);
			if (not std::isfinite(hdr.detected_near_z[v]) or not std::isfinite(hdr.detected_far_z[v]) or
			    hdr.detected_near_z[v] <= 0.0f or not far_ok)
			{
				clip_valid = false;
				break;
			}
		}
		if (clip_valid)
		{
			out.detected_near_z = {hdr.detected_near_z[0], hdr.detected_near_z[1]};
			out.detected_far_z = {hdr.detected_far_z[0], hdr.detected_far_z[1]};
			out.has_detected_clip_z = true;
		}
	}
	out.flags = spacewarp_flag_external_src;
	if ((hdr.flags & ext_depth_ipc::slot_flag_discontinuity) != 0 or force_discontinuity_next)
	{
		out.flags |= spacewarp_flag_discontinuity;
		force_discontinuity_next = false;
	}
	if (hdr.flags & ext_depth_ipc::slot_flag_infinite_far)
		out.flags |= spacewarp_flag_infinite_far;

	out.has_residual_mv = mv_valid;
	if (mv_valid)
	{
		out.mv_width = hdr.mv_width;
		out.mv_height = hdr.mv_height;
		out.mv_max_abs_ndc = hdr.mv_max_abs_ndc;
		out.mv_bbox = mv_bbox;
		out.flags |= spacewarp_flag_has_mv;
		if (hdr.mv_flags & ext_depth_ipc::kMvAbsoluteXY)
			out.flags |= spacewarp_flag_mv_absolute;
		diag_mv_frames.fetch_add(1, std::memory_order_relaxed);
		diag_mv_draws.fetch_add(hdr.mv_avatar_draws, std::memory_order_relaxed);
		diag_mv_skipped.fetch_add(hdr.mv_skipped_draws, std::memory_order_relaxed);
	}
	else
	{
		out.mv_width = 0;
		out.mv_height = 0;
		out.mv_max_abs_ndc = 2.0f;
		out.mv_bbox = {};
		out.mv_pixels.clear();
	}

	if (not producer_active)
		U_LOG_I("External depth: receiving frames (%ux%u, %u-bit) from producer%s",
		        out.width,
		        out.height,
		        out.precision_bits,
		        (hdr.flags & ext_depth_ipc::slot_flag_app_display_time) ? ", paired by application frame" : "");

	if ((hdr.flags & ext_depth_ipc::slot_flag_app_display_time) and not tagged_seen.exchange(true))
		U_LOG_I("External depth: producer tags frames with the application display time, pairing by frame");

	producer_active = true;
	last_consumed_seq = std::max(last_consumed_seq, hdr.frame_seq);
	last_valid_rx_ns = now_ns;
	++accepted_count;
	return acquire_status::ok;
}

external_depth_receiver::acquire_status external_depth_receiver::match_app_frame(
        int64_t app_display_time_ns,
        int64_t now_ns,
        acquired_frame & out,
        bool & overwritten)
{
	overwritten = false;
	if (not shm)
		return acquire_status::no_producer;

	uint64_t latest_seq = 0;
	acquire_status st{};
	if (not check_producer(now_ns, latest_seq, st))
		return st;

	// Display times are at least a few ms apart: allow for rounding in the application
	constexpr int64_t tolerance_ns = 500'000;
	int best = -1;
	uint32_t best_s1 = 0;
	ext_depth_ipc::depth_slot_header_t best_hdr{};
	bool any_tagged = false;
	int64_t newest_tag = 0;
	for (uint32_t s = 0; s < ext_depth_ipc::kNumSlots; ++s)
	{
		const uint32_t s1 = __atomic_load_n(&shm->slots[s].hdr.state_seq, __ATOMIC_ACQUIRE);
		if ((s1 & 1u) != 0u or s1 == 0u)
			continue;
		ext_depth_ipc::depth_slot_header_t hdr{};
		std::memcpy(&hdr, &shm->slots[s].hdr, sizeof(hdr));
		std::atomic_thread_fence(std::memory_order_acquire);
		if (__atomic_load_n(&shm->slots[s].hdr.state_seq, __ATOMIC_RELAXED) != s1)
			continue;
		if (not(hdr.flags & ext_depth_ipc::slot_flag_app_display_time) or hdr.frame_seq > latest_seq)
			continue;
		if (not any_tagged or hdr.producer_timestamp_ns > newest_tag)
			newest_tag = hdr.producer_timestamp_ns;
		any_tagged = true;
		if (std::abs(hdr.producer_timestamp_ns - app_display_time_ns) <= tolerance_ns and
		    (best < 0 or hdr.frame_seq > best_hdr.frame_seq))
		{
			best = int(s);
			best_s1 = s1;
			best_hdr = hdr;
		}
	}

	if (best >= 0)
		return copy_slot(uint32_t(best), best_s1, best_hdr, now_ns, out);

	if (any_tagged and newest_tag > app_display_time_ns + tolerance_ns)
	{
		overwritten = true;
		return acquire_status::stale_or_torn;
	}
	return check_timeout(now_ns);
}

uint64_t external_depth_receiver::notify_generation() noexcept
{
	std::lock_guard lk(udp_cv_mutex);
	return udp_notify_gen;
}

void external_depth_receiver::wait_for_notify(uint64_t seen_gen, std::chrono::microseconds max_wait) noexcept
{
	if (max_wait <= std::chrono::microseconds::zero())
		return;
	std::unique_lock lk(udp_cv_mutex);
	udp_cv.wait_for(lk, max_wait, [&]() {
		return udp_notify_gen != seen_gen or udp_stopping;
	});
}

void external_depth_receiver::cancel_waits() noexcept
{
	{
		std::lock_guard lk(udp_cv_mutex);
		udp_stopping = true;
	}
	udp_cv.notify_all();
}

external_depth_receiver::acquire_status external_depth_receiver::try_acquire_frame(
        int64_t now_ns,
        uint64_t prev_server_frame_id,
        acquired_frame & out)
{
	if (not shm)
		return acquire_status::no_producer;

	const int64_t max_age_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(cfg.max_frame_age).count();

	uint64_t latest_seq = 0;
	acquire_status st{};
	if (not check_producer(now_ns, latest_seq, st))
		return st;

	if (latest_seq == last_consumed_seq)
		return check_timeout(now_ns);

	// Deterministic slot derivation eliminates latest_slot/latest_frame_seq skew.
	uint32_t s = static_cast<uint32_t>(latest_seq % ext_depth_ipc::kNumSlots);
	uint32_t s1 = __atomic_load_n(&shm->slots[s].hdr.state_seq, __ATOMIC_ACQUIRE);
	if ((s1 & 1u) != 0u or s1 == 0u)
	{
		// Writer is mid-write on slot s; fall back once to previous slot.
		s = (s + ext_depth_ipc::kNumSlots - 1u) % ext_depth_ipc::kNumSlots;
		s1 = __atomic_load_n(&shm->slots[s].hdr.state_seq, __ATOMIC_ACQUIRE);
		if ((s1 & 1u) != 0u or s1 == 0u)
			return reject_frame(now_ns);
	}

	ext_depth_ipc::depth_slot_header_t hdr{};
	std::memcpy(&hdr, &shm->slots[s].hdr, sizeof(hdr));

	// Verify monotonic unconsumed sequence on the selected slot (especially after fallback).
	if (hdr.frame_seq <= last_consumed_seq or hdr.frame_seq > latest_seq)
	{
		// Fallback slot was already consumed; wait for current write to complete.
		return check_timeout(now_ns);
	}

	// Freshness check: prefer Linux CLOCK_MONOTONIC UDP receipt stamp if present.
	bool fresh = true;
	const bool tagged = (hdr.flags & ext_depth_ipc::slot_flag_app_display_time) != 0;
	if (udp_fd >= 0 and slot_rx[s].frame_seq.load(std::memory_order_acquire) == hdr.frame_seq)
	{
		const int64_t rx_ns = slot_rx[s].monotonic_ns.load(std::memory_order_acquire);
		if (rx_ns > 0 and (now_ns - rx_ns) > max_age_ns)
			fresh = false;
	}
	else if (not tagged and hdr.producer_timestamp_ns > 0 and now_ns >= hdr.producer_timestamp_ns and
	         (now_ns - hdr.producer_timestamp_ns) < 10'000'000'000LL)
	{
		// Producer clock shares Linux CLOCK_MONOTONIC epoch (within 10s sanity window).
		if ((now_ns - hdr.producer_timestamp_ns) > max_age_ns)
			fresh = false;
	}
	else if (prev_server_frame_id > 1 and hdr.echoed_server_frame > 0 and
	         hdr.echoed_server_frame + 1 < prev_server_frame_id)
	{
		// Clock epoch differs (e.g. Wine QPC without UDP ping): fall back to server_frame_id echo.
		fresh = false;
	}

	if (not fresh)
	{
		// Confirm the header snapshot was NOT torn before advancing last_consumed_seq.
		std::atomic_thread_fence(std::memory_order_acquire);
		const uint32_t s2 = __atomic_load_n(&shm->slots[s].hdr.state_seq, __ATOMIC_RELAXED);
		if (s1 == s2)
			last_consumed_seq = hdr.frame_seq;
		return reject_frame(now_ns);
	}

	st = copy_slot(s, s1, hdr, now_ns, out);
	if (st == acquire_status::ok and hdr.echoed_server_frame > 0)
	{
		const int64_t lag = int64_t(prev_server_frame_id) - int64_t(hdr.echoed_server_frame);
		const size_t bucket = lag < 0 ? 0 : size_t(std::min<int64_t>(lag, 5) + 1);
		diag_lag[bucket].fetch_add(1, std::memory_order_relaxed);
	}
	return st;
}

external_depth_receiver::acquire_status external_depth_receiver::wait_and_try_acquire_frame(
        uint64_t prev_server_frame_id,
        std::chrono::microseconds max_wait,
        acquired_frame & out)
{
	uint64_t seen_gen = 0;
	{
		std::lock_guard lk(udp_cv_mutex);
		seen_gen = udp_notify_gen;
	}

	auto st = try_acquire_frame(os_monotonic_get_ns(), prev_server_frame_id, out);
	if (st == acquire_status::ok)
		diag_wait_immediate.fetch_add(1, std::memory_order_relaxed);
	if (st != acquire_status::no_new_frame or max_wait <= std::chrono::microseconds::zero())
		return st;

	const bool has_producer =
	        producer_active or
	        (shm != nullptr and
	         __atomic_load_n(&shm->producer.producer_magic, __ATOMIC_ACQUIRE) == ext_depth_ipc::kShmMagic and
	         __atomic_load_n(&shm->producer.latest_frame_seq, __ATOMIC_ACQUIRE) > 0);
	if (not has_producer)
		return st;

	using clock = std::chrono::steady_clock;
	const auto wait_start = clock::now();
	const auto deadline = wait_start + max_wait;
	constexpr auto poll_slice = std::chrono::microseconds(250);

	while (true)
	{
		const auto now_tp = clock::now();
		if (now_tp >= deadline)
		{
			if (st == acquire_status::no_new_frame)
				diag_wait_missed.fetch_add(1, std::memory_order_relaxed);
			return st;
		}

		const auto remaining = deadline - now_tp;
		const auto slice = std::min<clock::duration>(poll_slice, remaining);

		{
			std::unique_lock lk(udp_cv_mutex);
			udp_cv.wait_for(lk, slice, [&]() {
				return udp_notify_gen != seen_gen or udp_stopping;
			});
			if (udp_stopping)
				return st;
			seen_gen = udp_notify_gen;
		}

		st = try_acquire_frame(os_monotonic_get_ns(), prev_server_frame_id, out);
		if (st == acquire_status::ok)
		{
			diag_wait_ok.fetch_add(1, std::memory_order_relaxed);
			diag_wait_ok_us.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(clock::now() - wait_start).count()),
			                          std::memory_order_relaxed);
		}
		if (st != acquire_status::no_new_frame)
			return st;
	}
}

void external_depth_receiver::run_udp(std::stop_token stop)
{
	pthread_setname_np(pthread_self(), "external_depth");

	using clock = std::chrono::steady_clock;
	const auto log_period = std::chrono::seconds(5);
	auto next_log = clock::now() + log_period;

	int packets = 0;
	int rejected = 0;
	int64_t age_sum_ns = 0;

	while (not stop.stop_requested())
	{
		pollfd p{.fd = udp_fd, .events = POLLIN, .revents = 0};
		int r = poll(&p, 1, 100);
		if (r > 0 and (p.revents & POLLIN))
		{
			uint8_t buf[64];
			ssize_t n = recv(udp_fd, buf, sizeof(buf), 0);
			if (n == static_cast<ssize_t>(sizeof(ext_depth_ipc::udp_notify_packet)))
			{
				ext_depth_ipc::udp_notify_packet pkt{};
				std::memcpy(&pkt, buf, sizeof(pkt));
				if (pkt.magic == ext_depth_ipc::kUdpMagic and
				    pkt.version == ext_depth_ipc::kUdpVersion and
				    pkt.slot_idx < ext_depth_ipc::kNumSlots)
				{
					const int64_t rx_ns = os_monotonic_get_ns();
					slot_rx[pkt.slot_idx].monotonic_ns.store(rx_ns, std::memory_order_relaxed);
					slot_rx[pkt.slot_idx].frame_seq.store(pkt.frame_seq, std::memory_order_release);
					{
						std::lock_guard lk(udp_cv_mutex);
						++udp_notify_gen;
					}
					udp_cv.notify_all();
					++packets;
					if (pkt.producer_timestamp_ns > 0 and rx_ns >= pkt.producer_timestamp_ns)
						age_sum_ns += (rx_ns - pkt.producer_timestamp_ns);
				}
				else
				{
					++rejected;
				}
			}
			else if (n >= 0)
			{
				++rejected;
			}
		}

		auto now = clock::now();
		if (now >= next_log)
		{
			if (packets or rejected)
			{
				U_LOG_D("External depth UDP: %.1f pings/s, %d rejected, mean producer age %.2f ms",
				        packets / std::chrono::duration<double>(log_period).count(),
				        rejected,
				        packets ? (age_sum_ns / packets) / 1e6 : 0.0);
			}
			{
				uint32_t lag[7];
				for (size_t i = 0; i < 7; ++i)
					lag[i] = diag_lag[i].exchange(0, std::memory_order_relaxed);
				const uint32_t imm = diag_wait_immediate.exchange(0, std::memory_order_relaxed);
				const uint32_t ok = diag_wait_ok.exchange(0, std::memory_order_relaxed);
				const uint32_t missed = diag_wait_missed.exchange(0, std::memory_order_relaxed);
				const uint64_t ok_us = diag_wait_ok_us.exchange(0, std::memory_order_relaxed);
				uint32_t pd[5];
				for (size_t i = 0; i < 5; ++i)
					pd[i] = diag_pair_delay[i].exchange(0, std::memory_order_relaxed);
				const uint32_t p_late = diag_pair_late.exchange(0, std::memory_order_relaxed);
				const uint32_t p_over = diag_pair_overwritten.exchange(0, std::memory_order_relaxed);
				const uint32_t p_other = diag_pair_other.exchange(0, std::memory_order_relaxed);
				const uint32_t app_frames = diag_app_frames.exchange(0, std::memory_order_relaxed);
				if (pd[0] or pd[1] or pd[2] or pd[3] or pd[4] or p_late or p_over or p_other)
				{
					U_LOG_I("External depth app frame pairing: matched after commit <1ms:%u <2.5ms:%u <5ms:%u <10ms:%u >=10ms:%u | late=%u overwritten=%u other=%u | app frames=%u",
					        pd[0], pd[1], pd[2], pd[3], pd[4], p_late, p_over, p_other, app_frames);
				}
				if (imm or ok or missed)
				{
					U_LOG_I("External depth pairing: lag(prev_frame-echo) <0:%u 0:%u 1:%u 2:%u 3:%u 4:%u >=5:%u | ready=%u waited=%u (avg %.2f ms) missed=%u",
					        lag[0], lag[1], lag[2], lag[3], lag[4], lag[5], lag[6],
					        imm, ok, ok ? ok_us / 1000.0 / ok : 0.0, missed);
				}
				const uint32_t mv_f = diag_mv_frames.exchange(0, std::memory_order_relaxed);
				const uint32_t mv_d = diag_mv_draws.exchange(0, std::memory_order_relaxed);
				const uint32_t mv_s = diag_mv_skipped.exchange(0, std::memory_order_relaxed);
				if (mv_f or mv_d or mv_s)
				{
					U_LOG_I("External avatar residual MV: frames=%u replayed_draws=%u skipped_draws=%u",
					        mv_f, mv_d, mv_s);
				}
			}
			packets = rejected = 0;
			age_sum_ns = 0;
			next_log = now + log_period;
		}
	}
}

} // namespace wivrn
