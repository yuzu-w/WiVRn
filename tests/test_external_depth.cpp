/*
 * WiVRn VR streaming - Stage 3 External Depth SHM Seqlock & Mock Producer Integration Test
 */

#include "driver/external_depth.h"
#include "os/os_time.h"
#include "spacewarp_codec.h"

#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <netinet/in.h>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace wivrn;
using namespace wivrn::ext_depth_ipc;

namespace
{

external_depth_shm * map_producer_shm(const std::string & path, int & out_fd)
{
	out_fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
	assert(out_fd >= 0);
	void * ptr = mmap(nullptr, sizeof(external_depth_shm), PROT_READ | PROT_WRITE, MAP_SHARED, out_fd, 0);
	assert(ptr != MAP_FAILED);
	return static_cast<external_depth_shm *>(ptr);
}

void write_test_slot(
        external_depth_shm * shm,
        uint64_t frame_seq,
        uint16_t w,
        uint16_t h,
        uint16_t fill_value,
        int64_t ts_ns,
        uint64_t echoed_server_frame,
        uint32_t flags = slot_flag_valid,
        float near_z = 0.05f,
        float far_z = 1000.0f,
        uint8_t precision = 12,
        uint32_t override_payload_bytes = 0xFFFFFFFFu)
{
	const uint32_t s = static_cast<uint32_t>(frame_seq % kNumSlots);
	auto & slot = shm->slots[s];

	const uint32_t old_seq = __atomic_load_n(&slot.hdr.state_seq, __ATOMIC_RELAXED);
	const uint32_t seq_odd = (old_seq + 1u) | 1u;
	__atomic_store_n(&slot.hdr.state_seq, seq_odd, __ATOMIC_RELAXED);
	std::atomic_thread_fence(std::memory_order_acq_rel);

	const uint32_t payload_bytes = (override_payload_bytes == 0xFFFFFFFFu)
	                                       ? static_cast<uint32_t>(w) * h * 2u * sizeof(uint16_t)
	                                       : override_payload_bytes;

	slot.hdr.flags = flags;
	slot.hdr.frame_seq = frame_seq;
	slot.hdr.producer_timestamp_ns = ts_ns;
	slot.hdr.echoed_server_frame = echoed_server_frame;
	slot.hdr.width = w;
	slot.hdr.height = h;
	slot.hdr.depth_format = static_cast<uint8_t>(spacewarp_depth_format::d16_log_depth);
	slot.hdr.precision_bits = precision;
	slot.hdr.near_z[0] = near_z;
	slot.hdr.near_z[1] = near_z;
	slot.hdr.far_z[0] = far_z;
	slot.hdr.far_z[1] = far_z;
	slot.hdr.payload_bytes = payload_bytes;
	slot.hdr.reserved1 = 0;
	std::memset(slot.hdr.view_matrix, 0, sizeof(slot.hdr.view_matrix));
	slot.hdr.pose_flags = 0;
	slot.hdr.ipd_world = 0.0f;
	slot.hdr.detected_near_z[0] = 0.0f;
	slot.hdr.detected_near_z[1] = 0.0f;
	slot.hdr.detected_far_z[0] = 0.0f;
	slot.hdr.detected_far_z[1] = 0.0f;
	slot.hdr.mv_flags = 0;
	slot.hdr.mv_payload_bytes = 0;
	std::memset(slot.hdr.mv_bbox, 0, sizeof(slot.hdr.mv_bbox));
	slot.hdr.mv_width = 0;
	slot.hdr.mv_height = 0;
	slot.hdr.mv_max_abs_ndc = 2.0f;
	slot.hdr.mv_avatar_draws = 0;
	slot.hdr.mv_skipped_draws = 0;
	std::memset(slot.hdr.reserved3, 0, sizeof(slot.hdr.reserved3));

	if (payload_bytes > 0 and payload_bytes <= sizeof(slot.pixels))
	{
		const size_t count = payload_bytes / sizeof(uint16_t);
		for (size_t i = 0; i < count; ++i)
			slot.pixels[i] = fill_value;
	}

	__atomic_store_n(&slot.hdr.state_seq, seq_odd + 1u, __ATOMIC_RELEASE);
	__atomic_store_n(&shm->producer.producer_magic, kShmMagic, __ATOMIC_RELAXED);
	__atomic_store_n(&shm->producer.producer_version, kShmVersion, __ATOMIC_RELAXED);
	__atomic_store_n(&shm->producer.latest_slot, s, __ATOMIC_RELAXED);
	__atomic_store_n(&shm->producer.producer_pid, static_cast<uint64_t>(getpid()), __ATOMIC_RELAXED);
	__atomic_store_n(&shm->producer.latest_frame_seq, frame_seq, __ATOMIC_RELEASE);
}

void test_mock_python_integration(const std::string & shm_path)
{
	external_depth_receiver::config cfg{
	        .shm_path = shm_path,
	        .udp_port = 19022,
	        .max_frame_age = std::chrono::milliseconds(100),
	        .timeout = std::chrono::milliseconds(200),
	        .requested_width = 128,
	        .requested_height = 128,
	        .requested_format = spacewarp_depth_format::d16_log_depth,
	        .requested_precision = 12,
	};
	external_depth_receiver rx(cfg);
	assert(rx.is_ready());
	rx.update_server_state(100, os_monotonic_get_ns(), 2);

	// Launch tools/mock_external_depth.py as child process
	pid_t pid = fork();
	assert(pid >= 0);
	if (pid == 0)
	{
		execlp("python3",
		       "python3",
		       "tools/mock_external_depth.py",
		       "--shm-path",
		       shm_path.c_str(),
		       "--udp-port",
		       "19022",
		       "--pattern",
		       "boxes",
		       "--fps",
		       "120",
		       "--frames",
		       "12",
		       "--drop-every",
		       "6",
		       "--camera-pose",
		       "--avatar-mv",
		       "--quiet",
		       nullptr);
		_exit(127);
	}

	external_depth_receiver::acquired_frame frame;
	spacewarp_codec_context codec_ctx;
	std::vector<uint8_t> comp;
	std::vector<uint16_t> dec;

	int got_valid = 0;
	int got_discontinuity = 0;
	uint64_t srv_frame = 100;

	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (std::chrono::steady_clock::now() < deadline and (got_valid + got_discontinuity) < 8)
	{
		const int64_t now_ns = os_monotonic_get_ns();
		rx.update_server_state(++srv_frame, now_ns, 2);
		auto st = rx.try_acquire_frame(now_ns, srv_frame - 1, frame);
		if (st == external_depth_receiver::acquire_status::ok)
		{
			if (frame.discontinuity_only)
			{
				assert((frame.flags & spacewarp_flag_discontinuity) != 0);
				assert((frame.flags & spacewarp_flag_external_src) != 0);
				++got_discontinuity;
			}
			else
			{
				assert(frame.width == 128 and frame.height == 128);
				assert(frame.precision_bits == 12);
				assert(frame.pixels.size() == 128u * 128u * 2u);
				assert((frame.flags & spacewarp_flag_external_src) != 0);
				assert(frame.has_camera_pose);
				assert(std::abs(frame.ipd_world - 0.064f) < 1e-5f);
				assert(frame.has_detected_clip_z);
				assert(std::abs(frame.detected_near_z[0] - 0.05f) < 1e-5f);
				assert(std::abs(frame.detected_far_z[0] - 1000.0f) < 1e-3f);
				assert(frame.has_residual_mv);
				assert((frame.flags & spacewarp_flag_has_mv) != 0);
				assert(frame.mv_width == 128 and frame.mv_height == 128);
				assert(not frame.mv_pixels.empty());
				assert(frame.mv_pixels[0] == 0 and frame.mv_pixels[1] == 0);
				assert(frame.mv_pixels[frame.mv_pixels.size() - 2] == spacewarp_mv_zero_avatar_sentinel);
				assert(frame.mv_pixels[frame.mv_pixels.size() - 1] == spacewarp_mv_zero_avatar_sentinel);

				// Verify Stage 2 codec roundtrip on mock producer output (depth + residual MV)
				uint32_t raw_bytes = 0;
				assert(spacewarp_encode_depth(codec_ctx, frame.pixels, frame.width, frame.height, frame.precision_bits, spacewarp_compression::zlib_med_bs, comp, raw_bytes));
				assert(spacewarp_decode_depth(codec_ctx, comp, raw_bytes, frame.width, frame.height, frame.precision_bits, spacewarp_compression::zlib_med_bs, false, dec));
				assert(dec == frame.pixels);
				std::vector<uint8_t> mv_comp;
				std::vector<int16_t> mv_dec;
				uint32_t mv_raw_bytes = 0;
				assert(spacewarp_encode_residual_mv(codec_ctx, frame.mv_pixels, spacewarp_compression::zlib_med_bs, mv_comp, mv_raw_bytes));
				assert(spacewarp_decode_residual_mv(codec_ctx, mv_comp, mv_raw_bytes, spacewarp_compression::zlib_med_bs, mv_dec));
				assert(mv_dec == frame.mv_pixels);
				++got_valid;
			}
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}

	int status = 0;
	waitpid(pid, &status, 0);
	assert(WIFEXITED(status) and WEXITSTATUS(status) == 0);
	assert(got_valid >= 6);
	assert(got_discontinuity >= 1);
	std::printf("  [PASS] mock_external_depth.py integration: %d valid frames + %d discontinuity markers verified + codec roundtrip\n",
	            got_valid,
	            got_discontinuity);
}

void test_stale_corrupt_fallback_timeout(const std::string & shm_path)
{
	external_depth_receiver::config cfg{
	        .shm_path = shm_path,
	        .udp_port = 0, // pure SHM mode
	        .max_frame_age = std::chrono::milliseconds(35),
	        .timeout = std::chrono::milliseconds(150),
	        .requested_width = 64,
	        .requested_height = 64,
	};
	external_depth_receiver rx(cfg);

	int pfd = -1;
	external_depth_shm * shm = map_producer_shm(shm_path, pfd);
	external_depth_receiver::acquired_frame out;
	uint64_t seq = 1;

	// 1) Stale frame (100 ms old > 35 ms max_age) must be rejected
	int64_t now = os_monotonic_get_ns();
	write_test_slot(shm, seq++, 64, 64, 1234, now - 100'000'000LL, 10);
	assert(rx.try_acquire_frame(now, 10, out) == external_depth_receiver::acquire_status::stale_or_torn);

	// 2) Corrupt headers: odd width, wrong payload_bytes, invalid near_z, NaN, invalid precision
	write_test_slot(shm, seq++, 63, 64, 100, now, 11);
	assert(rx.try_acquire_frame(now, 11, out) == external_depth_receiver::acquire_status::stale_or_torn);

	write_test_slot(shm, seq++, 64, 64, 100, now, 12, slot_flag_valid, 0.05f, 1000.0f, 12, 123);
	assert(rx.try_acquire_frame(now, 12, out) == external_depth_receiver::acquire_status::stale_or_torn);

	write_test_slot(shm, seq++, 64, 64, 100, now, 13, slot_flag_valid, 10.0f, 5.0f, 12);
	assert(rx.try_acquire_frame(now, 13, out) == external_depth_receiver::acquire_status::stale_or_torn);

	write_test_slot(shm, seq++, 64, 64, 100, now, 14, slot_flag_valid, std::numeric_limits<float>::quiet_NaN(), 100.0f, 12);
	assert(rx.try_acquire_frame(now, 14, out) == external_depth_receiver::acquire_status::stale_or_torn);

	write_test_slot(shm, seq++, 64, 64, 100, now, 15, slot_flag_valid, 0.05f, 1000.0f, 7);
	assert(rx.try_acquire_frame(now, 15, out) == external_depth_receiver::acquire_status::stale_or_torn);

	// 3) Valid fresh frame succeeds
	const uint64_t valid_seq = seq++;
	write_test_slot(shm, valid_seq, 64, 64, 2222, now, 16);
	assert(rx.try_acquire_frame(now, 16, out) == external_depth_receiver::acquire_status::ok);
	assert(out.producer_frame_seq == valid_seq);
	assert(out.pixels[0] == 2222 and out.pixels.back() == 2222);
	assert(rx.is_producer_active());

	// 4) Duplicate read of same frame returns no_new_frame
	assert(rx.try_acquire_frame(now + 10'000'000LL, 17, out) == external_depth_receiver::acquire_status::no_new_frame);

	// 5) Fallback to previous slot when latest slot is mid-write (odd state_seq)
	const uint64_t fallback_seq = seq++;
	write_test_slot(shm, fallback_seq, 64, 64, 3333, now + 15'000'000LL, 18);
	const uint64_t midwrite_seq = seq++;
	const uint32_t mid_s = static_cast<uint32_t>(midwrite_seq % kNumSlots);
	__atomic_store_n(&shm->slots[mid_s].hdr.state_seq, 101u, __ATOMIC_RELEASE); // odd = busy
	__atomic_store_n(&shm->producer.latest_frame_seq, midwrite_seq, __ATOMIC_RELEASE);

	assert(rx.try_acquire_frame(now + 16'000'000LL, 18, out) == external_depth_receiver::acquire_status::ok);
	assert(out.producer_frame_seq == fallback_seq);
	assert(out.pixels[0] == 3333);

	// 6) Timeout after >= 150 ms without new valid frames
	assert(rx.try_acquire_frame(now + 200'000'000LL, 25, out) == external_depth_receiver::acquire_status::timed_out);
	assert(not rx.is_producer_active());

	// 7) Timeout on rejection path: active producer writes a corrupt header and stops
	const int64_t t2 = now + 250'000'000LL;
	const uint64_t resume_seq = seq++;
	write_test_slot(shm, resume_seq, 64, 64, 4444, t2, 26);
	assert(rx.try_acquire_frame(t2, 26, out) == external_depth_receiver::acquire_status::ok);
	assert(rx.is_producer_active());

	const uint64_t corrupt_seq = seq++;
	write_test_slot(shm, corrupt_seq, 64, 64, 100, t2 + 10'000'000LL, 27, slot_flag_valid, 10.0f, 5.0f, 12);
	assert(rx.try_acquire_frame(t2 + 10'000'000LL, 27, out) == external_depth_receiver::acquire_status::stale_or_torn);
	assert(rx.is_producer_active());
	assert(rx.try_acquire_frame(t2 + 160'000'000LL, 30, out) == external_depth_receiver::acquire_status::timed_out);
	assert(not rx.is_producer_active());

	// 8) Timeout on rejection path: active producer crashes mid-write leaving both latest & fallback slots odd
	const int64_t t3 = t2 + 200'000'000LL;
	const uint64_t resume_seq2 = seq++;
	write_test_slot(shm, resume_seq2, 64, 64, 5555, t3, 31);
	assert(rx.try_acquire_frame(t3, 31, out) == external_depth_receiver::acquire_status::ok);
	assert(rx.is_producer_active());

	const uint64_t crash_seq = seq++;
	const uint32_t cs0 = static_cast<uint32_t>(crash_seq % kNumSlots);
	const uint32_t cs1 = (cs0 + kNumSlots - 1u) % kNumSlots;
	__atomic_store_n(&shm->slots[cs0].hdr.state_seq, 201u, __ATOMIC_RELEASE); // odd
	__atomic_store_n(&shm->slots[cs1].hdr.state_seq, 203u, __ATOMIC_RELEASE); // odd
	__atomic_store_n(&shm->producer.latest_frame_seq, crash_seq, __ATOMIC_RELEASE);

	assert(rx.try_acquire_frame(t3 + 10'000'000LL, 32, out) == external_depth_receiver::acquire_status::stale_or_torn);
	assert(rx.is_producer_active());
	assert(rx.try_acquire_frame(t3 + 160'000'000LL, 35, out) == external_depth_receiver::acquire_status::timed_out);
	assert(not rx.is_producer_active());

	munmap(shm, sizeof(external_depth_shm));
	close(pfd);
	std::printf("  [PASS] stale, corrupt, fallback-slot, duplicate, and rejection-path timeout tests verified\n");
}

void test_concurrent_seqlock_stress(const std::string & shm_path)
{
	external_depth_receiver::config cfg{
	        .shm_path = shm_path,
	        .udp_port = 0,
	        .max_frame_age = std::chrono::milliseconds(500),
	        .timeout = std::chrono::milliseconds(1000),
	        .requested_width = 128,
	        .requested_height = 128,
	};
	external_depth_receiver rx(cfg);

	int pfd = -1;
	external_depth_shm * shm = map_producer_shm(shm_path, pfd);

	std::atomic<bool> stop_writer{false};
	std::thread writer([&]() {
		uint64_t seq = 1;
		while (not stop_writer.load(std::memory_order_relaxed))
		{
			const uint16_t fill = static_cast<uint16_t>(seq & 0x0FFFu);
			write_test_slot(shm, seq, 128, 128, fill, os_monotonic_get_ns(), seq);
			++seq;
		}
	});

	external_depth_receiver::acquired_frame out;
	int accepted = 0;
	int attempts = 0;
	while (accepted < 250 and attempts < 50000)
	{
		++attempts;
		auto st = rx.try_acquire_frame(os_monotonic_get_ns(), 0, out);
		if (st == external_depth_receiver::acquire_status::ok)
		{
			const uint16_t expected = static_cast<uint16_t>(out.producer_frame_seq & 0x0FFFu);
			assert(out.pixels.size() == 128u * 128u * 2u);
			// Every single pixel MUST match expected — zero torn frames allowed!
			for (uint16_t v: out.pixels)
				assert(v == expected);
			++accepted;
		}
	}

	stop_writer.store(true, std::memory_order_relaxed);
	writer.join();
	assert(accepted >= 100);

	munmap(shm, sizeof(external_depth_shm));
	close(pfd);
	std::printf("  [PASS] concurrent lock-free seqlock stress: %d/%d frames verified 100%% tear-free\n", accepted, attempts);
}

void send_udp_ping(int udp_port, uint64_t frame_seq, int64_t ts_ns)
{
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	assert(fd >= 0);
	sockaddr_in addr{};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(static_cast<uint16_t>(udp_port));
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	udp_notify_packet pkt{
	        .magic = kUdpMagic,
	        .version = kUdpVersion,
	        .slot_idx = static_cast<uint16_t>(frame_seq % kNumSlots),
	        .frame_seq = frame_seq,
	        .producer_timestamp_ns = ts_ns,
	};
	ssize_t sent = sendto(fd, &pkt, sizeof(pkt), 0, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr));
	assert(sent == static_cast<ssize_t>(sizeof(pkt)));
	close(fd);
}

void test_wait_and_try_acquire(const std::string & shm_udp_path, const std::string & shm_only_path)
{
	using clock = std::chrono::steady_clock;

	// (a) + (b) UDP-notified mode: immediate return when no producer exists,
	// then prompt wake on SHM write + WVDP UDP ping ~1.5 ms later.
	{
		constexpr int udp_port = 19023;
		external_depth_receiver::config cfg{
		        .shm_path = shm_udp_path,
		        .udp_port = udp_port,
		        .max_frame_age = std::chrono::milliseconds(50),
		        .timeout = std::chrono::milliseconds(200),
		        .requested_width = 64,
		        .requested_height = 64,
		};
		external_depth_receiver rx(cfg);
		external_depth_receiver::acquired_frame out;

		// (b) No producer exists -> returns no_producer immediately (< 1 ms).
		const auto t0 = clock::now();
		auto st0 = rx.wait_and_try_acquire_frame(10, std::chrono::milliseconds(10), out);
		const auto no_prod_us = std::chrono::duration_cast<std::chrono::microseconds>(clock::now() - t0).count();
		assert(st0 == external_depth_receiver::acquire_status::no_producer);
		assert(no_prod_us < 1000);

		int pfd = -1;
		external_depth_shm * shm = map_producer_shm(shm_udp_path, pfd);

		// Prime producer_active with Frame 1.
		const int64_t ts1 = os_monotonic_get_ns();
		write_test_slot(shm, 1, 64, 64, 0x0111, ts1, 10);
		send_udp_ping(udp_port, 1, ts1);
		assert(rx.try_acquire_frame(os_monotonic_get_ns(), 10, out) == external_depth_receiver::acquire_status::ok);
		assert(out.producer_frame_seq == 1);
		assert(rx.is_producer_active());

		// Zero max_wait with no new frame returns immediately (< 1 ms).
		const auto tz = clock::now();
		assert(rx.wait_and_try_acquire_frame(11, std::chrono::microseconds(0), out) ==
		       external_depth_receiver::acquire_status::no_new_frame);
		const auto zero_wait_us = std::chrono::duration_cast<std::chrono::microseconds>(clock::now() - tz).count();
		assert(zero_wait_us < 1000);

		// (a) Producer publishes Frame 2 + UDP ping ~1.5 ms later -> wakes promptly before 10 ms deadline.
		std::atomic<bool> producer_ready{false};
		std::thread producer([&]() {
			producer_ready.store(true, std::memory_order_release);
			std::this_thread::sleep_for(std::chrono::microseconds(1500));
			const int64_t ts2 = os_monotonic_get_ns();
			write_test_slot(shm, 2, 64, 64, 0x0A55, ts2, 11);
			send_udp_ping(udp_port, 2, ts2);
		});
		while (not producer_ready.load(std::memory_order_acquire))
			std::this_thread::yield();

		const auto t_udp = clock::now();
		auto st_udp = rx.wait_and_try_acquire_frame(11, std::chrono::milliseconds(10), out);
		const auto udp_wake_us = std::chrono::duration_cast<std::chrono::microseconds>(clock::now() - t_udp).count();
		producer.join();

		assert(st_udp == external_depth_receiver::acquire_status::ok);
		assert(out.producer_frame_seq == 2);
		assert(out.pixels.size() == 64u * 64u * 2u);
		assert(out.pixels[0] == 0x0A55 and out.pixels.back() == 0x0A55);
		assert(udp_wake_us < 9000);

		// Active producer but no frame arrives -> returns no_new_frame after bounded wait.
		const auto t_bound = clock::now();
		auto st_bound = rx.wait_and_try_acquire_frame(12, std::chrono::milliseconds(2), out);
		const auto bound_us = std::chrono::duration_cast<std::chrono::microseconds>(clock::now() - t_bound).count();
		assert(st_bound == external_depth_receiver::acquire_status::no_new_frame);
		assert(bound_us >= 1500 and bound_us < 20000);

		munmap(shm, sizeof(external_depth_shm));
		close(pfd);
		std::printf("  [PASS] wait_and_try_acquire (UDP): no_producer=%ldus, udp_wake=%ldus (seq=2), bounded_timeout=%ldus\n",
		            long(no_prod_us),
		            long(udp_wake_us),
		            long(bound_us));
	}

	// (c) SHM-only mode (udp_port = 0): immediate return without producer, then 250 us bounded poll
	// acquires a frame arriving ~1 ms later.
	{
		external_depth_receiver::config cfg{
		        .shm_path = shm_only_path,
		        .udp_port = 0,
		        .max_frame_age = std::chrono::milliseconds(50),
		        .timeout = std::chrono::milliseconds(200),
		        .requested_width = 64,
		        .requested_height = 64,
		};
		external_depth_receiver rx(cfg);
		external_depth_receiver::acquired_frame out;

		const auto t0 = clock::now();
		assert(rx.wait_and_try_acquire_frame(0, std::chrono::milliseconds(10), out) ==
		       external_depth_receiver::acquire_status::no_producer);
		const auto no_prod_us = std::chrono::duration_cast<std::chrono::microseconds>(clock::now() - t0).count();
		assert(no_prod_us < 1000);

		int pfd = -1;
		external_depth_shm * shm = map_producer_shm(shm_only_path, pfd);

		// Prime producer_active with Frame 1.
		write_test_slot(shm, 1, 64, 64, 0x0222, os_monotonic_get_ns(), 20);
		assert(rx.try_acquire_frame(os_monotonic_get_ns(), 20, out) == external_depth_receiver::acquire_status::ok);
		assert(out.producer_frame_seq == 1);

		// Producer writes Frame 2 ~1 ms later with NO UDP ping.
		std::atomic<bool> producer_ready{false};
		std::thread producer([&]() {
			producer_ready.store(true, std::memory_order_release);
			std::this_thread::sleep_for(std::chrono::microseconds(1000));
			write_test_slot(shm, 2, 64, 64, 0x05AA, os_monotonic_get_ns(), 21);
		});
		while (not producer_ready.load(std::memory_order_acquire))
			std::this_thread::yield();

		const auto t_shm = clock::now();
		auto st_shm = rx.wait_and_try_acquire_frame(21, std::chrono::milliseconds(10), out);
		const auto shm_wake_us = std::chrono::duration_cast<std::chrono::microseconds>(clock::now() - t_shm).count();
		producer.join();

		assert(st_shm == external_depth_receiver::acquire_status::ok);
		assert(out.producer_frame_seq == 2);
		assert(out.pixels.size() == 64u * 64u * 2u);
		assert(out.pixels[0] == 0x05AA and out.pixels.back() == 0x05AA);
		assert(shm_wake_us < 9000);

		munmap(shm, sizeof(external_depth_shm));
		close(pfd);
		std::printf("  [PASS] wait_and_try_acquire (SHM-only): no_producer=%ldus, shm_poll=%ldus (seq=2)\n",
		            long(no_prod_us),
		            long(shm_wake_us));
	}
}

} // namespace

void test_app_frame_pairing(const std::string & shm_path)
{
	external_depth_receiver::config cfg{
	        .shm_path = shm_path,
	        .udp_port = 0,
	        .max_frame_age = std::chrono::milliseconds(35),
	        .timeout = std::chrono::milliseconds(150),
	        .requested_width = 64,
	        .requested_height = 64,
	};
	external_depth_receiver rx(cfg);
	int pfd = -1;
	external_depth_shm * shm = map_producer_shm(shm_path, pfd);
	external_depth_receiver::acquired_frame out;
	const int64_t now = os_monotonic_get_ns();
	const int64_t period = 16'666'667;
	const int64_t t0 = now + 40'000'000; // display times are in the future
	const uint32_t tagged = slot_flag_valid | slot_flag_app_display_time;
	bool overwritten = false;

	// Publication reaches the control block
	rx.publish_app_frame(t0);
	assert(__atomic_load_n(&shm->server.app_display_time_ns, __ATOMIC_ACQUIRE) == t0);
	static_assert(offsetof(server_control_t, app_display_time_ns) == 48);

	// Nothing yet: not tagged, no producer
	assert(not rx.tags_app_frames());
	assert(rx.match_app_frame(t0, now, out, overwritten) == external_depth_receiver::acquire_status::no_producer);

	// Frames t0 and t0 + period published; asking for t0 + period gets the right one even though
	// t0 is also there, and asking for t0 afterwards still works (out of order commits)
	write_test_slot(shm, 1, 64, 64, 1000, t0, 1, tagged);
	write_test_slot(shm, 2, 64, 64, 2000, t0 + period, 2, tagged);
	assert(rx.match_app_frame(t0 + period, now, out, overwritten) == external_depth_receiver::acquire_status::ok);
	assert(out.pixels[0] == 2000 and out.producer_frame_seq == 2);
	assert(rx.tags_app_frames());
	assert(rx.match_app_frame(t0, now, out, overwritten) == external_depth_receiver::acquire_status::ok);
	assert(out.pixels[0] == 1000);
	// The same application frame shown twice gets the same depth again
	assert(rx.match_app_frame(t0, now, out, overwritten) == external_depth_receiver::acquire_status::ok);
	assert(out.pixels[0] == 1000);

	// Not there yet (the producer is behind): wait
	assert(rx.match_app_frame(t0 + 2 * period, now, out, overwritten) == external_depth_receiver::acquire_status::no_new_frame);
	assert(not overwritten);
	// Rounding within 0.5 ms still matches
	write_test_slot(shm, 3, 64, 64, 3000, t0 + 2 * period + 300'000, 3, tagged);
	assert(rx.match_app_frame(t0 + 2 * period, now, out, overwritten) == external_depth_receiver::acquire_status::ok);
	assert(out.pixels[0] == 3000);

	// The producer skipped a frame: newer frames there, this one never comes
	write_test_slot(shm, 4, 64, 64, 5000, t0 + 4 * period, 4, tagged);
	assert(rx.match_app_frame(t0 + 3 * period, now, out, overwritten) == external_depth_receiver::acquire_status::stale_or_torn);
	assert(overwritten);

	// Ring wrapped: t0 is gone (4 slots), reported as overwritten
	write_test_slot(shm, 5, 64, 64, 6000, t0 + 5 * period, 5, tagged);
	assert(rx.match_app_frame(t0, now, out, overwritten) == external_depth_receiver::acquire_status::stale_or_torn);
	assert(overwritten);

	// Torn slot (writer busy) is skipped, not returned
	__atomic_store_n(&shm->slots[5 % kNumSlots].hdr.state_seq, 1001u, __ATOMIC_RELEASE);
	assert(rx.match_app_frame(t0 + 5 * period, now, out, overwritten) == external_depth_receiver::acquire_status::no_new_frame);

	// The legacy path ignores the future timestamp of tagged frames for freshness
	write_test_slot(shm, 6, 64, 64, 7000, t0 + 6 * period, 6, tagged);
	assert(rx.try_acquire_frame(now, 6, out) == external_depth_receiver::acquire_status::ok);
	assert(out.pixels[0] == 7000);

	munmap(shm, sizeof(external_depth_shm));
	close(pfd);
	std::printf("  [PASS] application frame pairing: match by display time, out of order, repeat, wait, skipped, wrapped, torn\n");
}

void test_v2_camera_pose_and_clip_z(const std::string & shm_path)
{
	external_depth_receiver::config cfg{
	        .shm_path = shm_path,
	        .udp_port = 0,
	        .max_frame_age = std::chrono::milliseconds(35),
	        .timeout = std::chrono::milliseconds(150),
	        .requested_width = 64,
	        .requested_height = 64,
	};
	external_depth_receiver rx(cfg);
	int pfd = -1;
	external_depth_shm * shm = map_producer_shm(shm_path, pfd);
	external_depth_receiver::acquired_frame out;
	const int64_t now = os_monotonic_get_ns();

	// Helper to write a valid slot plus v2 pose/clip fields while keeping state_seq odd during write
	auto write_v2 = [&](uint64_t seq, uint32_t extra_flags, const float vm[2][12], uint32_t pflags, float ipd, float dnz, float dfz) {
		const uint32_t s = static_cast<uint32_t>(seq % kNumSlots);
		auto & slot = shm->slots[s];
		const uint32_t old_seq = __atomic_load_n(&slot.hdr.state_seq, __ATOMIC_RELAXED);
		const uint32_t seq_odd = (old_seq + 1u) | 1u;
		__atomic_store_n(&slot.hdr.state_seq, seq_odd, __ATOMIC_RELAXED);
		std::atomic_thread_fence(std::memory_order_acq_rel);

		slot.hdr.flags = slot_flag_valid | extra_flags;
		slot.hdr.frame_seq = seq;
		slot.hdr.producer_timestamp_ns = now;
		slot.hdr.echoed_server_frame = 1;
		slot.hdr.width = 64;
		slot.hdr.height = 64;
		slot.hdr.depth_format = static_cast<uint8_t>(spacewarp_depth_format::d16_log_depth);
		slot.hdr.precision_bits = 12;
		slot.hdr.near_z[0] = slot.hdr.near_z[1] = 0.05f;
		slot.hdr.far_z[0] = slot.hdr.far_z[1] = 1000.0f;
		slot.hdr.payload_bytes = 64u * 64u * 2u * sizeof(uint16_t);
		std::memcpy(slot.hdr.view_matrix, vm, sizeof(slot.hdr.view_matrix));
		slot.hdr.pose_flags = pflags;
		slot.hdr.ipd_world = ipd;
		slot.hdr.detected_near_z[0] = slot.hdr.detected_near_z[1] = dnz;
		slot.hdr.detected_far_z[0] = slot.hdr.detected_far_z[1] = dfz;
		std::fill_n(slot.pixels, 64u * 64u * 2u, uint16_t(777));

		__atomic_store_n(&slot.hdr.state_seq, seq_odd + 1u, __ATOMIC_RELEASE);
		__atomic_store_n(&shm->producer.producer_magic, kShmMagic, __ATOMIC_RELAXED);
		__atomic_store_n(&shm->producer.producer_version, kShmVersion, __ATOMIC_RELAXED);
		__atomic_store_n(&shm->producer.producer_pid, static_cast<uint64_t>(getpid()), __ATOMIC_RELAXED);
		__atomic_store_n(&shm->producer.latest_frame_seq, seq, __ATOMIC_RELEASE);
	};

	const float vm_ok[2][12] = {
	        {1, 0, 0, 0.032f, 0, 1, 0, -1.6f, 0, 0, -1, 0.5f},
	        {1, 0, 0, -0.032f, 0, 1, 0, -1.6f, 0, 0, -1, 0.5f},
	};
	write_v2(1,
	         slot_flag_camera_pose | slot_flag_detected_clip_z,
	         vm_ok,
	         pose_flag_verified_by_vp | pose_flag_left_handed_world,
	         0.064f,
	         0.015f,
	         500.0f);
	assert(rx.try_acquire_frame(now, 1, out) == external_depth_receiver::acquire_status::ok);
	assert(out.has_camera_pose);
	assert(out.pose_flags == (pose_flag_verified_by_vp | pose_flag_left_handed_world));
	assert(std::abs(out.ipd_world - 0.064f) < 1e-6f);
	assert(std::abs(out.view_matrix[0][3] - 0.032f) < 1e-6f);
	assert(std::abs(out.view_matrix[1][10] - (-1.0f)) < 1e-6f);
	assert(out.has_detected_clip_z);
	assert(std::abs(out.detected_near_z[0] - 0.015f) < 1e-6f);
	assert(std::abs(out.detected_far_z[1] - 500.0f) < 1e-4f);

	// NaN in camera pose must drop pose without rejecting the depth pixels
	float vm_nan[2][12];
	std::memcpy(vm_nan, vm_ok, sizeof(vm_nan));
	vm_nan[1][7] = std::numeric_limits<float>::quiet_NaN();
	write_v2(2, slot_flag_camera_pose | slot_flag_detected_clip_z, vm_nan, pose_flag_left_handed_world, 0.064f, 0.05f, 0.01f);
	assert(rx.try_acquire_frame(now, 1, out) == external_depth_receiver::acquire_status::ok);
	assert(out.pixels[0] == 777);
	assert(not out.has_camera_pose);
	assert(not out.has_detected_clip_z);

	// Infinite Far: detected_far_z == 0 is valid when slot_flag_infinite_far is set
	write_v2(3,
	         slot_flag_camera_pose | slot_flag_detected_clip_z | slot_flag_infinite_far,
	         vm_ok,
	         pose_flag_verified_by_vp | pose_flag_left_handed_world,
	         0.064f,
	         0.02f,
	         0.0f);
	assert(rx.try_acquire_frame(now, 1, out) == external_depth_receiver::acquire_status::ok);
	assert((out.flags & spacewarp_flag_infinite_far) != 0);
	assert(out.has_camera_pose);
	assert(out.has_detected_clip_z);
	assert(std::abs(out.detected_near_z[0] - 0.02f) < 1e-6f);
	assert(out.detected_far_z[0] == 0.0f);
	assert(out.detected_far_z[1] == 0.0f);

	// Without slot_flag_infinite_far, detected_far_z == 0 must be rejected without dropping depth pixels
	write_v2(4,
	         slot_flag_detected_clip_z,
	         vm_ok,
	         0,
	         0.064f,
	         0.02f,
	         0.0f);
	assert(rx.try_acquire_frame(now, 1, out) == external_depth_receiver::acquire_status::ok);
	assert(out.pixels[0] == 777);
	assert(not out.has_detected_clip_z);

	munmap(shm, sizeof(external_depth_shm));
	close(pfd);
	std::printf("  [PASS] WVD1 v3 256B slot header: camera pose, detected clip Z, infinite far, and NaN pose fallback\n");
}

void test_v3_residual_mv_validation(const std::string & shm_path)
{
	external_depth_receiver::config cfg{
	        .shm_path = shm_path,
	        .udp_port = 0,
	        .max_frame_age = std::chrono::milliseconds(100),
	        .timeout = std::chrono::milliseconds(200),
	        .requested_width = 64,
	        .requested_height = 64,
	};
	external_depth_receiver rx(cfg);
	int pfd = -1;
	external_depth_shm * shm = map_producer_shm(shm_path, pfd);
	const int64_t now = os_monotonic_get_ns();

	assert(shm->server.mv_capabilities == kMvAbsoluteXY);
	// 1. Valid sparse residual MV with sentinels (0,0), (-32768,-32768), and non-zero delta
	{
		write_test_slot(shm, 1, 64, 64, 555, now, 1, slot_flag_valid | slot_flag_has_residual_mv);
		auto & slot = shm->slots[1 % kNumSlots];
		slot.hdr.mv_width = 64;
		slot.hdr.mv_height = 64;
		slot.hdr.mv_max_abs_ndc = 2.0f;
		slot.hdr.mv_bbox[0][0] = 10;
		slot.hdr.mv_bbox[0][1] = 12;
		slot.hdr.mv_bbox[0][2] = 14;
		slot.hdr.mv_bbox[0][3] = 15; // 4x3 = 12 px
		slot.hdr.mv_bbox[1][0] = 0;
		slot.hdr.mv_bbox[1][1] = 0;
		slot.hdr.mv_bbox[1][2] = 0;
		slot.hdr.mv_bbox[1][3] = 0; // empty eye 1
		slot.hdr.mv_payload_bytes = 12 * 2 * sizeof(int16_t);
		slot.hdr.mv_avatar_draws = 7;
		slot.hdr.mv_skipped_draws = 2;
		for (size_t i = 0; i < 12; ++i)
		{
			slot.mv_pixels[i * 2] = (i == 0) ? 0 : (i == 1) ? spacewarp_mv_zero_avatar_sentinel : int16_t(3277);
			slot.mv_pixels[i * 2 + 1] = (i == 0) ? 0 : (i == 1) ? spacewarp_mv_zero_avatar_sentinel : int16_t(-1638);
		}
		external_depth_receiver::acquired_frame out;
		assert(rx.try_acquire_frame(now, 1, out) == external_depth_receiver::acquire_status::ok);
		assert(out.has_residual_mv);
		assert((out.flags & spacewarp_flag_has_mv) != 0);
		assert((out.flags & spacewarp_flag_mv_absolute) == 0);
		assert(out.mv_pixels.size() == 24);
		assert(out.mv_pixels[0] == 0 and out.mv_pixels[1] == 0);
		assert(out.mv_pixels[2] == spacewarp_mv_zero_avatar_sentinel and out.mv_pixels[3] == spacewarp_mv_zero_avatar_sentinel);
		assert(out.mv_pixels[4] == 3277 and out.mv_pixels[5] == -1638);
	}

	// Same bytes, different motion semantics. Invalid modes must not poison depth.
	external_depth_receiver::acquired_frame decoded;
	for (uint32_t seq: {2u, 3u})
	{
		write_test_slot(shm, seq, 64, 64, 555, now, 1, slot_flag_valid | slot_flag_has_residual_mv);
		auto & slot = shm->slots[seq % kNumSlots];
		slot.hdr.mv_width = slot.hdr.mv_height = 64;
		slot.hdr.mv_max_abs_ndc = 2.0f;
		slot.hdr.mv_bbox[0][2] = slot.hdr.mv_bbox[0][3] = 1;
		slot.hdr.mv_payload_bytes = 4;
		slot.hdr.mv_flags = seq == 2 ? kMvAbsoluteXY : 0x80000001u;
		slot.mv_pixels[0] = slot.mv_pixels[1] = spacewarp_mv_zero_avatar_sentinel;
		assert(rx.try_acquire_frame(now, 1, decoded) == external_depth_receiver::acquire_status::ok);
		assert(decoded.pixels[0] == 555);
		assert((decoded.flags & spacewarp_mv_flags) == (seq == 2 ? spacewarp_mv_flags : 0));
		assert(decoded.has_residual_mv == (seq == 2));
		assert(decoded.mv_pixels.size() == (seq == 2 ? 2u : 0u));
	}

	// 2. Malformed bbox (x1 > mv_width) drops MV cleanly without dropping valid depth pixels
	{
		write_test_slot(shm, 4, 64, 64, 888, now, 1, slot_flag_valid | slot_flag_has_residual_mv);
		auto & slot = shm->slots[4 % kNumSlots];
		slot.hdr.mv_width = 64;
		slot.hdr.mv_height = 64;
		slot.hdr.mv_max_abs_ndc = 2.0f;
		slot.hdr.mv_bbox[0][0] = 10;
		slot.hdr.mv_bbox[0][1] = 10;
		slot.hdr.mv_bbox[0][2] = 99; // invalid > 64
		slot.hdr.mv_bbox[0][3] = 20;
		slot.hdr.mv_payload_bytes = 89 * 10 * 4;
		external_depth_receiver::acquired_frame out;
		assert(rx.try_acquire_frame(now, 1, out) == external_depth_receiver::acquire_status::ok);
		assert(out.pixels[0] == 888);
		assert(not out.has_residual_mv);
		assert((out.flags & spacewarp_flag_has_mv) == 0);
	}

	munmap(shm, sizeof(external_depth_shm));
	close(pfd);
	std::printf("  [PASS] WVD1 v3 residual MV seqlock read, sentinel preservation, and malformed bbox fallback\n");
}

int main()
{
	const std::string base = "/tmp/wivrn_ext_depth_ut_" + std::to_string(getpid());
	const std::string p1 = base + "_mock.shm";
	const std::string p2 = base + "_edge.shm";
	const std::string p3 = base + "_stress.shm";
	const std::string p4 = base + "_wait_udp.shm";
	const std::string p5 = base + "_wait_shm.shm";
	const std::string p6 = base + "_app_pair.shm";
	const std::string p7 = base + "_v2_pose.shm";
	const std::string p8 = base + "_v3_mv.shm";

	auto cleanup = [&]() {
		unlink(p1.c_str());
		unlink(p2.c_str());
		unlink(p3.c_str());
		unlink(p4.c_str());
		unlink(p5.c_str());
		unlink(p6.c_str());
		unlink(p7.c_str());
		unlink(p8.c_str());
	};
	cleanup();

	std::printf("Running external_depth IPC tests...\n");
	test_mock_python_integration(p1);
	test_stale_corrupt_fallback_timeout(p2);
	test_concurrent_seqlock_stress(p3);
	test_wait_and_try_acquire(p4, p5);
	test_app_frame_pairing(p6);
	test_v2_camera_pose_and_clip_z(p7);
	test_v3_residual_mv_validation(p8);
	cleanup();

	std::printf("ALL external_depth IPC unit & integration tests PASSED!\n");
	return 0;
}
