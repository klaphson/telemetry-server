.PHONY: configure build run run-service test sanitizer-build sanitizer-test fuzz-test fuzz-build stress-build stress-test crash-restart-test benchmark-build benchmark benchmark-matrix benchmark-test benchmark-ipc multi-client-test monitoring-test process-failure-test profile-syscalls profile-cpu-build profile-cpu profile-cpu-check profile-cpu-test format format-check tidy-configure tidy hooks clean docker-build docker-shell docker-run

format:
	pre-commit run --all-files

format-check:
	bash tests/check_format.sh

tidy-configure:
	cmake -S . -B build-tidy -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=clang++-18 -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DBUILD_TESTING=OFF -DTELEMETRY_BUILD_BENCHMARKS=ON -DTELEMETRY_BUILD_LIBFUZZER=OFF

tidy: tidy-configure
	python3 tests/run_clang_tidy.py build-tidy

hooks:
	pre-commit install

configure:
	cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug

build: configure
	cmake --build build

run: build
	./build/telemetry-server

run-service: build
	runuser -u telemetry -- \
		./build/telemetry-server \
		--data-file /var/lib/telemetry-server/telemetry.bin

test: build
	ctest --test-dir build --output-on-failure

sanitizer-build:
	cmake -S . -B build-sanitized -G Ninja -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON -DTELEMETRY_ENABLE_SANITIZERS=ON
	cmake --build build-sanitized

sanitizer-test: sanitizer-build
	bash tests/run_sanitizers.sh build-sanitized

fuzz-test: sanitizer-build
	bash tests/run_sanitizers.sh build-sanitized -R '(^telemetry_codec_fuzz_|seeded stream fuzz)'

# Optional separate Clang build; no Catch2 download or normal build changes.
fuzz-build:
	cmake -S . -B build-fuzz -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=OFF -DTELEMETRY_BUILD_LIBFUZZER=ON
	cmake --build build-fuzz --target telemetry-codec-libfuzzer

stress-build:
	cmake -S . -B build-stress -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON -DTELEMETRY_ENABLE_STRESS_TESTS=ON
	cmake --build build-stress --target telemetry-server telemetry-multi-client-test

stress-test: stress-build
	ctest --test-dir build-stress -L '^long$$' --no-tests=error --output-on-failure

crash-restart-test: build
	ctest --test-dir build -R '^telemetry_crash_restart_' --no-tests=error --output-on-failure

benchmark-build:
	cmake -S . -B build-bench -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DTELEMETRY_BUILD_BENCHMARKS=ON
	cmake --build build-bench

benchmark: benchmark-build
	bash bench/run_benchmark.sh

benchmark-matrix: benchmark-build
	bash bench/run_benchmark.sh 500000 128 19000 --batches 1,32,128,512 --repeat 3

benchmark-test:
	python3 -m unittest discover -s bench -p 'test_*.py'

multi-client-test: build
	ctest --test-dir build -R '^telemetry_multi_client_' --output-on-failure

process-failure-test: build
	ctest --test-dir build -R '^telemetry_process_failure_' --output-on-failure

storage-recovery-test: build
	ctest --test-dir build -R '^telemetry_storage_recovery_' --output-on-failure

monitoring-test: build
	ctest --test-dir build -R '^telemetry_monitoring_' --output-on-failure

benchmark-ipc: benchmark-build
	mkdir -p build-ipc-results
	bash bench/run_benchmark.sh 1000000 128 19000 --repeat 5 --csv build-ipc-results/batched.csv

profile-syscalls: benchmark-build
	python3 bench/profile_syscalls.py --frames 10000 --batch 128 --port 19000

profile-cpu-build:
	cmake -S . -B build-perf -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DTELEMETRY_BUILD_BENCHMARKS=ON -DTELEMETRY_PROFILE_CPU=ON
	cmake --build build-perf

profile-cpu-test: profile-cpu-build
	./build-perf/telemetry-profile-cpu --self-test

profile-cpu-check: profile-cpu-build
	./build-perf/telemetry-profile-cpu --check

profile-cpu: profile-cpu-build
	./build-perf/telemetry-profile-cpu --frames 1000000 --batch 128 --repeat 20

clean:
	rm -rf build

docker-build:
	docker compose build

docker-shell:
	docker compose up -d --build dev
	docker compose exec dev bash

docker-run:
	docker compose run --rm dev bash -lc "cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug && cmake --build build && ./build/telemetry-server"
