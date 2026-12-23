// SPDX-License-Identifier: GPL-3.0-or-later
#include "../server/compositor/flow_history.h"
#include "../server/compositor/flow_residual.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace f = wivrn::flow;
constexpr int size = 384, pixels = size * size;
#define CHECK(x)                                      \
	do                                            \
	{                                             \
		if (!(x))                             \
			throw std::runtime_error(#x); \
	} while (false)

static void test_history()
{
	f::rgb_history h;
	std::array<int, f::rgb_history::capacity> id{};
	auto submit = [&](int frame) {
		const auto slot = h.writable();
		CHECK(slot >= 0);
		id[slot] = frame;
		return h.publish(slot);
	};
	CHECK(!submit(100) && !h.available());
	CHECK(!submit(101) && h.available());
	const auto first = h.take();
	CHECK(!submit(102));
	for (int i = 103; i <= 130; ++i)
		CHECK(submit(i));
	CHECK(id[first.previous] == 100 && id[first.current] == 101);
	h.release();
	const auto latest = h.take();
	CHECK(id[latest.previous] == 129 && id[latest.current] == 130);
	CHECK(!submit(131));
	h.reset();
	CHECK(!h.available() && !submit(1) && !h.available());
	CHECK(id[latest.previous] == 129 && id[latest.current] == 130);
	h.release();
	CHECK(!submit(2));
	const auto after = h.take();
	CHECK(id[after.previous] == 1 && id[after.current] == 2);
	h.release();
}

static void test_filter(int n)
{
	const int count = n * n, center = count / 2 + n / 2;
	std::vector<f::sample> samples(count);
	std::vector<float> rgb(3 * count, 100), previous(rgb);
	auto & s = samples[center];
	s.total = s.residual = {4.f / n, 0};
	s.status = f::decision::stationary;
	auto run = [&] { return f::filter(samples, rgb, previous, true); };
	CHECK(run().flat == 1 && s.filtered().x == 0 && s.residual.x > 0);
	rgb[center + count] = 200;
	CHECK(run().mismatch == 1);
	previous[center + count - 2] = 200;
	CHECK(run().kept() == 1 && s.filtered().x == s.residual.x);
	s.camera = {2, 0};
	CHECK(run().mismatch == 1 && s.filtered().x == 0);
	s.camera = {};
	previous[center + count] = 200;
	CHECK(run().mismatch == 1);
	CHECK(f::filter(samples, rgb, previous, false).kept() == 1);
	s.residual = {0.2f / n, 0};
	CHECK(run().moving == 0 && s.filtered().x == 0);
	s.status = f::decision::invalid;
	CHECK(run().valid == 0);
}

static void test_post_mailbox()
{
	f::post_mailbox m;
	CHECK(!m.available());
	int w = m.initial_writer();
	CHECK(w == 0);
	std::array<int, f::post_mailbox::capacity> id{};

	id[w] = 10;
	auto r = m.publish(w);
	CHECK(!r.replaced && r.replaced_slot == -1 && r.next_writer >= 0 && r.next_writer != w);
	CHECK(m.available());
	w = r.next_writer;

	int proc = m.take();
	CHECK(proc == 0 && id[proc] == 10 && !m.available());

	// Overload while consumer still holds slot 0.
	for (int fnum = 11; fnum <= 25; ++fnum)
	{
		CHECK(w >= 0 && w != proc);
		id[w] = fnum;
		r = m.publish(w);
		CHECK(r.next_writer >= 0 && r.next_writer != proc && r.next_writer != w);
		if (fnum == 11)
			CHECK(!r.replaced && r.replaced_slot == -1);
		else
			CHECK(r.replaced && r.replaced_slot >= 0 && id[r.replaced_slot] == fnum - 1);
		w = r.next_writer;
	}
	CHECK(id[proc] == 10);
	m.release();
	proc = m.take();
	CHECK(proc >= 0 && id[proc] == 25 && !m.available());

	// Reset while processing with no pending item.
	CHECK(m.reset() == -1);
	CHECK(!m.available());

	// Publish pending while consumer still holds proc, then reset.
	CHECK(w >= 0 && w != proc);
	id[w] = 26;
	r = m.publish(w);
	CHECK(!r.replaced && r.next_writer >= 0 && r.next_writer != proc && r.next_writer != w);
	const int dropped = m.reset();
	CHECK(dropped == w && id[dropped] == 26 && !m.available());
	CHECK(id[proc] == 25);
	m.release();

	// Continued operation after reset.
	w = r.next_writer;
	id[w] = 100;
	r = m.publish(w);
	CHECK(!r.replaced && m.available());
	proc = m.take();
	CHECK(id[proc] == 100);
	m.release();
	CHECK(!m.available());
}

static void test_turn_summary()
{
	constexpr int n = 32;
	const float ndc_per_px = 2.f / n;
	std::vector<f::sample> samples(n * n);
	// Invalid samples must be ignored.
	for (auto & s: samples)
		s.status = f::decision::invalid;

	auto set_px = [&](int idx, float cx, float cy, float tx, float ty, f::decision st) {
		auto & s = samples[idx];
		s.camera = {cx * ndc_per_px, cy * ndc_per_px};
		s.total = {tx * ndc_per_px, ty * ndc_per_px};
		s.residual = {s.total.x - s.camera.x, s.total.y - s.camera.y};
		s.status = st;
	};
	auto near = [](float a, float b) { return std::abs(a - b) < 1e-4f; };

	// Undershot motion: total = 0.8 * camera -> residual = -0.2 * camera (opposite).
	for (int i = 0; i < 10; ++i)
		set_px(i, 10.f, 0.f, 8.f, 0.f, f::decision::keep);
	auto tm = f::summarize_turn(samples, n);
	CHECK(tm.valid_count == 10 && tm.cam_gt_3px == 10);
	CHECK(tm.raw_moving_3px == 10 && tm.raw_opposite_3px == 10);
	CHECK(tm.kept_moving_3px == 10 && tm.kept_opposite_3px == 10);
	CHECK(near(tm.over_3px.median_camera_px, 10.f));
	CHECK(near(tm.over_3px.median_total_px, 8.f));
	CHECK(near(tm.over_3px.median_residual_px, 2.f));
	CHECK(near(tm.over_3px.median_scale_ratio, 0.8f));
	CHECK(near(tm.over_3px.median_perp_px, 0.f));
	CHECK(tm.bins[2].count == 10);

	// Exact cancellation -> raw_moving_3px == 0.
	for (auto & s: samples)
		s.status = f::decision::invalid;
	for (int i = 0; i < 5; ++i)
		set_px(i, 6.f, 0.f, 6.f, 0.f, f::decision::stationary);
	tm = f::summarize_turn(samples, n);
	CHECK(tm.valid_count == 5 && tm.cam_gt_3px == 5 && tm.raw_moving_3px == 0 && tm.kept_moving_3px == 0);
	CHECK(near(tm.over_3px.median_scale_ratio, 1.f));
	CHECK(tm.bins[1].count == 5);

	// Perpendicular residual -> 0% opposite.
	for (auto & s: samples)
		s.status = f::decision::invalid;
	set_px(0, 2.f, 0.f, 2.f, 1.f, f::decision::keep);   // bin [1,3)
	set_px(1, 5.f, 0.f, 5.f, 2.f, f::decision::keep);   // bin [3,8)
	set_px(2, 18.f, 0.f, 18.f, 3.f, f::decision::keep); // bin [16,inf)
	tm = f::summarize_turn(samples, n);
	CHECK(tm.valid_count == 3 && tm.cam_gt_3px == 2);
	CHECK(tm.raw_moving_3px == 2 && tm.raw_opposite_3px == 0);
	CHECK(tm.kept_moving_3px == 2 && tm.kept_opposite_3px == 0);
	CHECK(tm.bins[0].count == 1 && tm.bins[1].count == 1 && tm.bins[3].count == 1);
	CHECK(near(tm.over_3px.median_scale_ratio, 1.f));
}

static void test_relative_deadzone_uncertainty_and_quantize()
{
	constexpr int n = 320;
	constexpr int pixels = n * n;
	std::vector<f::sample> samples(pixels);
	std::vector<float> rgb(3 * pixels, 100), prev(rgb);
	// Add texture around test pixel (100, 100) so +/-32 px lookup stays in bounds
	const int idx = 100 * n + 100;
	rgb[pixels + idx] = 200;
	prev[pixels + idx - 32] = 200;

	// Camera motion = 30 px, residual = 1.0 px (3.3% < 5% relative deadzone)
	auto & s = samples[idx];
	s.camera = {60.f / n, 0.f};
	s.total = {62.f / n, 0.f};
	s.residual = {2.f / n, 0.f};
	s.uncertainty = 1.5f;
	s.status = f::decision::stationary;

	auto c = f::filter(samples, rgb, prev, f::filter_params{.enabled = true, .dead_zone_px = 0.5f, .rel_dead_zone = 0.05f, .max_uncertainty = 0.f});
	CHECK(c.moving == 0 && s.status == f::decision::stationary);

	// Residual = 2.0 px (6.7% > 5%) passes deadzone, rejected by uncertainty gate
	s.residual = {4.f / n, 0.f};
	s.total = {64.f / n, 0.f};
	c = f::filter(samples, rgb, prev, f::filter_params{.enabled = true, .dead_zone_px = 0.5f, .rel_dead_zone = 0.05f, .max_uncertainty = 1.0f});
	CHECK(c.moving == 1 && c.uncertain == 1 && c.kept() == 0 && s.status == f::decision::uncertain);

	// Raising max_uncertainty keeps it
	s.status = f::decision::stationary;
	c = f::filter(samples, rgb, prev, f::filter_params{.enabled = true, .dead_zone_px = 0.5f, .rel_dead_zone = 0.05f, .max_uncertainty = 2.0f});
	CHECK(c.uncertain == 0 && c.kept() == 1 && s.status == f::decision::keep);

	// quantize_residual tests: all-zero fast path
	std::vector<f::sample> stereo(2 * pixels);
	std::vector<int8_t> out;
	auto qr = f::quantize_residual(stereo, n, {.grid_div = 2, .step_px = 0.25f}, out);
	CHECK(qr.width == 160 && qr.height == 160 && qr.nonzero_cells == 0 && out.empty());

	// 2x2 block with only 1 kept foreground pixel preserves exact edge velocity (not diluted by 3 stationary neighbors)
	const float ndc_per_px = 2.f / n;
	stereo[20 * n + 30].status = f::decision::keep;
	stereo[20 * n + 30].residual = {5.2f * ndc_per_px, -3.0f * ndc_per_px};
	stereo[pixels + 40 * n + 50].status = f::decision::keep;
	stereo[pixels + 40 * n + 50].residual = {-7.0f * ndc_per_px, 4.0f * ndc_per_px};
	qr = f::quantize_residual(stereo, n, {.grid_div = 2, .step_px = 0.25f}, out);
	CHECK(qr.nonzero_cells == 2 && out.size() == 2u * 160u * 160u * 2u);
	CHECK(qr.step_px == 0.25f);
	const size_t e0 = (10u * 160u + 15u) * 2u;
	const size_t e1 = (160u * 160u + 20u * 160u + 25u) * 2u;
	CHECK(out[e0] == 21 && out[e0 + 1] == -12); // round(5.2 / 0.25) = 21, -3.0 / 0.25 = -12
	CHECK(out[e1] == -28 && out[e1 + 1] == 16);

	// grid_div = 1
	qr = f::quantize_residual(stereo, n, {.grid_div = 1, .step_px = 0.25f}, out);
	CHECK(qr.width == 320 && qr.height == 320 && qr.nonzero_cells == 2);
	CHECK(out[(20u * 320u + 30u) * 2u] == 21);

	// Auto-step doubling when magnitude exceeds 127 * step_px (= 31.75 px)
	stereo[20 * n + 30].residual = {50.0f * ndc_per_px, 0.f};
	qr = f::quantize_residual(stereo, n, {.grid_div = 2, .step_px = 0.25f}, out);
	CHECK(qr.step_px == 0.5f && out[e0] == 100);
}

int main()
{
	test_history();
	test_post_mailbox();
	test_turn_summary();
	test_relative_deadzone_uncertainty_and_quantize();
	test_filter(256);
	test_filter(320);
	test_filter(384);
	f::frame a, b;
	a.id = 12;
	b.id = 11;
	for (int e = 0; e < 2; ++e)
	{
		a.pose[e].orientation.w = b.pose[e].orientation.w = 1;
		a.fov[e] = b.fov[e] = {-std::atan(1.f), std::atan(1.f), std::atan(1.f), -std::atan(1.f)};
	}
	f::depth d;
	d.id = a.id;
	d.width = 420;
	d.height = 440;
	d.near_z = {1, 1};
	d.far_z = {4, 4};
	d.precision = 12;
	const int n = d.width * d.height;
	d.codes.resize(2 * n);
	std::fill(d.codes.begin() + n, d.codes.end(), 4095);
	CHECK(f::matches(a, b, d));
	d.reference = 10;
	CHECK(!f::matches(a, b, d));
	b.id = 10;
	CHECK(f::matches(a, b, d));
	d.reference.reset();
	CHECK(!f::matches(a, b, d));
	b.id = 11;
	d.flags = wivrn::spacewarp_flag_discontinuity;
	CHECK(!f::matches(a, b, d));
	d.flags = 0;
	++a.epoch;
	CHECK(!f::matches(a, b, d));
	++b.epoch;
	CHECK(f::matches(a, b, d));

	std::vector<float> pred(6 * pixels);
	std::vector<f::sample> out(pixels);
	std::fill_n(pred.begin(), pixels, -5.f);
	std::fill_n(pred.begin() + pixels, pixels, 3.f);
	std::fill_n(pred.begin() + 4 * pixels, pixels, std::log(3.f));
	const int center = pixels / 2 + size / 2;
	auto & s = out[center];
	const float x = 10.f / size, y = -6.f / size;
	auto close = [](float l, float r) { return std::abs(l - r) < 1e-5f; };
	for (auto fmt: {wivrn::spacewarp_depth_format::d16_log_depth, wivrn::spacewarp_depth_format::d16_unorm_standard})
	{
		d.format = fmt;
		// A shift (+5,-3) has reverse flow (-5,+3). Half the horizontal
		// translation is tracked head motion, half is application movement.
		d.delta.position = {-x / 2, y, 0};
		a.pose[0].position.x = a.pose[1].position.x = -x / 2;
		f::analyze(a, b, d, 0, pred, out);
		CHECK(s.valid() && !out[0].valid());
		CHECK(close(s.total.x, x) && close(s.total.y, y));
		CHECK(close(s.residual.x, 0) && close(s.residual.y, 0));
		CHECK(close(s.uncertainty, std::log(2.f)));
		f::analyze(a, b, d, 1, pred, out);
		CHECK(close(s.camera.x, x / 4) && close(s.camera.y, y / 4));
		CHECK(close(s.residual.x, x * 0.75f) && close(s.residual.y, y * 0.75f));
	}
	d.delta.position = {};
	a.pose[0].position = {};
	b.fov[0].angleLeft = std::atan(-0.5f);
	b.fov[0].angleRight = std::atan(1.5f);
	f::analyze(a, b, d, 0, pred, out);
	CHECK(close(s.camera.x, 0.5f));
	// Check the direct depth decoder and a yaw around Y with asymmetric FOV.
	d.precision = 16;
	std::fill_n(d.codes.begin(), n, 65535);
	a.pose[0].position.x = 0.4f;
	const float yaw = 0.2f;
	a.pose[0].orientation = {0, std::sin(yaw / 2), 0, std::cos(yaw / 2)};
	f::analyze(a, b, d, 0, pred, out, false);
	const float ray = 1.f / size;
	const float projected = (ray * std::cos(yaw) - std::sin(yaw) + 0.4f / 4) / (ray * std::sin(yaw) + std::cos(yaw));
	CHECK(s.valid() && close(s.camera.x, ray + 0.5f - projected));
	pred[center] = NAN;
	f::analyze(a, b, d, 0, pred, out);
	CHECK(!s.valid());
	std::puts("PASS flow projection, frame matching, uncertainty, eye order, bounds, queue overload, reset and filtering");
}
