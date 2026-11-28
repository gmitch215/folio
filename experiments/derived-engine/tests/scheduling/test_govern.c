#include "../../src/scheduling/govern.h"
#include "core_test.h"

static dm_gov_in healthy(double now) {
	dm_gov_in in = {0};
	in.now = now;
	in.free_root = 800LL << 30;
	in.free_sys = 100LL << 30;
	in.spool_bytes = 1LL << 30;
	in.load1 = 2.0;
	in.own_threads = 1;
	in.rss = 1LL << 30;
	in.mem_avail = 16LL << 30;
	in.gpu_other = 0;
	return in;
}

static int has_trip(const dm_gov* g, const char* name) {
	for (int i = 0; i < g->ntrips; i++)
		if (!strcmp(g->trips[i].name, name)) return 1;
	return 0;
}

static void test_thresholds(void) {
	dm_cfg c;
	dm_cfg_defaults(&c);
	dm_gov g;
	dm_gov_init(&g);
	dm_gov_in in = healthy(100);
	CHECK(dm_gov_eval(&g, &in, &c) == 0 && g.ntrips == 0);

	in = healthy(100);
	in.free_root = 299LL << 30;
	CHECK(dm_gov_eval(&g, &in, &c) == (DM_PAUSE_FETCH | DM_PAUSE_DYN) && has_trip(&g, "free-root"));
	in.free_root = 300LL << 30;
	CHECK(dm_gov_eval(&g, &in, &c) == 0);

	in = healthy(100);
	in.free_sys = 29LL << 30;
	CHECK(dm_gov_eval(&g, &in, &c) == (DM_PAUSE_FETCH | DM_PAUSE_DYN) && has_trip(&g, "free-sys"));
	CHECK(strstr(g.trips[0].reason, "29 GiB"));

	in = healthy(100);
	// claims stop at 90% of the 60 GiB cap (54 GiB), before the cap and for dyn as well as fetch
	in.spool_bytes = 55LL << 30;
	CHECK(dm_gov_eval(&g, &in, &c) == (DM_PAUSE_FETCH | DM_PAUSE_DYN) && has_trip(&g, "spool"));
	in.spool_bytes = 61LL << 30;
	CHECK(dm_gov_eval(&g, &in, &c) == (DM_PAUSE_FETCH | DM_PAUSE_DYN) && has_trip(&g, "spool"));
	// system memory: new dyn and cpu claims stop under 4 GiB available; unknown never trips
	in = healthy(100);
	in.mem_avail = 3LL << 30;
	CHECK(dm_gov_eval(&g, &in, &c) == (DM_PAUSE_DYN | DM_PAUSE_CPU) && has_trip(&g, "free-mem"));
	CHECK(strstr(g.trips[0].reason, "3072 MiB"));
	in.mem_avail = -1;
	CHECK(dm_gov_eval(&g, &in, &c) == 0);
	in.spool_bytes = 54LL << 30;
	CHECK(dm_gov_eval(&g, &in, &c) == 0);
	in.spool_bytes = 40LL << 30;
	CHECK(dm_gov_eval(&g, &in, &c) == 0);

	in = healthy(100);
	in.load1 = 21.0;
	in.own_threads = 4;
	CHECK(dm_gov_eval(&g, &in, &c) == (DM_PAUSE_CPU | DM_PAUSE_DYN) && has_trip(&g, "load"));
	in.own_threads = 5;
	CHECK(dm_gov_eval(&g, &in, &c) == 0);

	in = healthy(100);
	in.lock_present = 1;
	CHECK(dm_gov_eval(&g, &in, &c) == DM_PAUSE_BIGFETCH && has_trip(&g, "netlock"));
	in.lock_own = 1;
	CHECK(dm_gov_eval(&g, &in, &c) == 0);

	in = healthy(100);
	in.gpu_other = 3LL << 30;
	CHECK(dm_gov_eval(&g, &in, &c) == DM_PAUSE_GPU && has_trip(&g, "gpu"));
	in.gpu_other = 2LL << 30;
	CHECK(dm_gov_eval(&g, &in, &c) == 0);
	in.gpu_other = -1;
	CHECK(dm_gov_eval(&g, &in, &c) == 0);

	in = healthy(100);
	in.free_root = 1LL << 30;
	in.spool_bytes = 90LL << 30;
	in.lock_present = 1;
	unsigned m = dm_gov_eval(&g, &in, &c);
	CHECK(m == (DM_PAUSE_FETCH | DM_PAUSE_DYN | DM_PAUSE_BIGFETCH) && g.ntrips == 3);
}

static void test_memory_hysteresis(void) {
	dm_cfg c;
	dm_cfg_defaults(&c);
	dm_gov g;
	dm_gov_init(&g);
	dm_gov_in in = healthy(10);
	in.rss = 8LL << 30;
	unsigned m = dm_gov_eval(&g, &in, &c);
	CHECK(
		(m & DM_PAUSE_CPU) && (m & DM_PAUSE_FETCH) && (m & DM_PAUSE_DYN) && (m & DM_PAUSE_GPU) &&
		has_trip(&g, "mem")
	);
	in.rss = 6600LL << 20;
	CHECK(dm_gov_eval(&g, &in, &c) != 0);
	in.rss = 5900LL << 20;
	CHECK(dm_gov_eval(&g, &in, &c) == 0);
	in.rss = 6500LL << 20;
	CHECK(dm_gov_eval(&g, &in, &c) == 0);
}

static void test_net(void) {
	dm_cfg c;
	dm_cfg_defaults(&c);
	dm_gov g;
	dm_gov_init(&g);
	uint64_t bytes = 1000000;
	double t = 0;
	dm_gov_in in = healthy(t);
	in.net_bytes = bytes;
	CHECK(dm_gov_eval(&g, &in, &c) == 0);
	// 5 MB/s of other traffic: trips only after 10 s
	int tripped_at = -1;
	for (int s = 1; s <= 15; s++) {
		t = s;
		bytes += 5u << 20;
		in = healthy(t);
		in.net_bytes = bytes;
		if (dm_gov_eval(&g, &in, &c) & DM_PAUSE_FETCH) {
			tripped_at = s;
			break;
		}
	}
	CHECK(tripped_at == 11);
	// own traffic is subtracted: still tripped while quiet < 60 s, and a burst resets the quiet
	// clock
	for (int s = 1; s <= 60; s++) {
		t += 1;
		bytes += 100;
		in = healthy(t);
		in.net_bytes = bytes;
		CHECK(dm_gov_eval(&g, &in, &c) & DM_PAUSE_FETCH);
	}
	t += 1;
	bytes += 100;
	in = healthy(t);
	in.net_bytes = bytes;
	CHECK((dm_gov_eval(&g, &in, &c) & DM_PAUSE_FETCH) == 0);

	dm_gov_init(&g);
	t = 0;
	bytes = 0;
	in = healthy(t);
	in.net_bytes = bytes;
	dm_gov_eval(&g, &in, &c);
	for (int s = 1; s <= 20; s++) {
		t = s;
		bytes += 4u << 20;
		in = healthy(t);
		in.net_bytes = bytes;
		in.own_rate = 4 << 20;
		CHECK((dm_gov_eval(&g, &in, &c) & DM_PAUSE_FETCH) == 0);
	}
	// a counter that went backwards (interface reset) does not trip
	in = healthy(t + 1);
	in.net_bytes = 5;
	CHECK((dm_gov_eval(&g, &in, &c) & DM_PAUSE_FETCH) == 0);
}

static void test_parsers(void) {
	const char* route = "Iface\tDestination\tGateway\tFlags\nwlan0\t00000000\t0100A8C0\t0003\neth1"
						"\t0000A8C0\t00000000\t0001\n";
	char ifc[32];
	CHECK(dm_gov_parse_default_iface(route, ifc, sizeof ifc) == 0 && !strcmp(ifc, "wlan0"));
	CHECK(
		dm_gov_parse_default_iface("Iface\tDestination\neth1\t0000A8C0\n", ifc, sizeof ifc) == -1
	);
	const char* dev =
		"Inter-|   Receive                                                |  Transmit\n"
		" face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs "
		"drop fifo colls carrier compressed\n"
		"    lo: 1000 10 0 0 0 0 0 0 1000 10 0 0 0 0 0 0\n"
		"wlan0: 5000 20 0 0 0 0 0 0 7000 15 0 0 0 0 0 0\n";
	uint64_t tot = 0;
	CHECK(dm_gov_parse_net_dev(dev, "wlan0", &tot) == 0 && tot == 12000);
	CHECK(dm_gov_parse_net_dev(dev, "lo", &tot) == 0 && tot == 2000);
	CHECK(dm_gov_parse_net_dev(dev, "eth9", &tot) == -1);
	CHECK(dm_gov_parse_gpu_mib("1234\n") == 1234 && dm_gov_parse_gpu_mib("  \n 77 \n") == 77);
	CHECK(dm_gov_parse_gpu_mib("N/A\n") == -1 && dm_gov_parse_gpu_mib("") == -1);
}

static void test_sample_and_store(const char* root) {
	dm_gov_in in;
	dm_gov_sample(&in, root, 3, 1000, 1);
	CHECK(in.free_root > 0 && in.free_sys > 0 && in.load1 >= 0 && in.rss > 0 && in.mem_avail > 0);
	CHECK(in.own_threads == 3 && in.own_rate == 1000 && in.lock_own == 1);
	CHECK(in.gpu_other >= -1);

	dm_cfg c;
	dm_cfg_defaults(&c);
	dm_gov g;
	dm_gov_init(&g);
	dm_gov_in h = healthy(5);
	h.free_root = 1;
	dm_gov_eval(&g, &h, &c);
	char p[700];
	snprintf(p, sizeof p, "%s/state/engine.db", root);
	dm_db* db;
	dm_error e;
	CHECK(dm_db_open(p, &db, &e) == DM_OK);
	dm_gov_store(&g, db);
	char v[512];
	CHECK(
		dm_ctl_get(db, "gov:mask", v, sizeof v) == 0 &&
		atoi(v) == (int) (DM_PAUSE_FETCH | DM_PAUSE_DYN)
	);
	CHECK(dm_ctl_get(db, "gov:trips", v, sizeof v) == 0 && strstr(v, "free-root|3|"));
	dm_db_close(db);
}

// Tctl held at the trip for 30 s pauses CPU, dyn and GPU work (fetch goes on) until it is 10 C
// lower; 95 C, the firmware's own target, never trips; 0 turns it off
static void test_temperature(void) {
	dm_cfg c;
	dm_cfg_defaults(&c);
	dm_gov g;
	dm_gov_init(&g);
	dm_gov_in in = healthy(10);
	in.tctl = 95;
	for (int i = 0; i < 100; i++, in.now += 2) CHECK(dm_gov_eval(&g, &in, &c) == 0);
	in.tctl = 96;
	CHECK(dm_gov_eval(&g, &in, &c) == 0);
	in.now += 20;
	CHECK(dm_gov_eval(&g, &in, &c) == 0);
	in.tctl = 95;
	in.now += 2;
	CHECK(dm_gov_eval(&g, &in, &c) == 0);
	in.tctl = 97;
	in.now += 2;
	CHECK(dm_gov_eval(&g, &in, &c) == 0);
	in.now += 30;
	unsigned m = dm_gov_eval(&g, &in, &c);
	CHECK(m == (DM_PAUSE_CPU | DM_PAUSE_DYN | DM_PAUSE_GPU) && has_trip(&g, "temp"));
	in.tctl = 87;
	in.now += 2;
	CHECK(dm_gov_eval(&g, &in, &c) != 0);
	in.tctl = 85;
	in.now += 2;
	CHECK(dm_gov_eval(&g, &in, &c) == 0);
	in.tctl = -1;
	CHECK(dm_gov_eval(&g, &in, &c) == 0);
	c.temp_trip = 0;
	in.tctl = 99;
	CHECK(dm_gov_eval(&g, &in, &c) == 0);
}

int main(void) {
	char root[600];
	make_root(root, sizeof root);
	test_thresholds();
	test_memory_hysteresis();
	test_temperature();
	test_net();
	test_parsers();
	test_sample_and_store(root);
	return t_done("test_govern");
}
