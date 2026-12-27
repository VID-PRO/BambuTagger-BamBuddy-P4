#pragma once

// Background maintenance: prunes expired auth tokens/rate-limit events, enforces
// library trash retention, and runs the throttled library/archive auto-purges
// (mirrors upstream's 15-minute asyncio sweepers in services/library_trash.py
// and services/archive_purge.py). Host simulator contract:
// run_sweepers() in tools/simulate_p4.py and tests/test_simulator_sweepers.py.

// Runs one sweep pass synchronously (safe to call from tests/startup).
void bam_sweepers_run_once(void);

// Starts the 15-minute FreeRTOS sweeper task (idempotent).
void bam_sweepers_start(void);
