"""Conservative, explicit standalone-CI reuse gate for LF-INT-03.

No product/runtime path imports this script. An omitted standalone component is
reused only with matching transitive tracked closure, an exact successful prior
OS/config job, unchanged test names/recipe, and matching current runner/toolchain
profile. Uncertain evidence triggers a fresh standalone build and exact CTest
run on the current aggregate runner; dependencies propagate to reverse users.
The seven explicit standalone components run in their own explicit CI jobs.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import subprocess
import sys

# Independently reviewed history pins (commit, tree, run, workflow, job count).
HISTORY_PINS = {
    "int01c": ("33f86a9ac0cb6f276accc8a1667b742e0c0f2b1b",
               "47487a325200b110343f469d97afd03c895e8ee8", 51954450744,
               "b32604b5a87a4347cadd41396fbde267edb37700", 36),
    "int01d": ("63a6979c226613bc311cd63ddb8655c08b948efd",
               "b83288141d84a701fe6bbee2b57d3d9204f65b5a", 51956693767,
               "6e39fb6a4f115afe6c11866dbb7e54b808e6d79d", 16),
}
CURRENT_WORKFLOW = "82ec05d35ddf94963eaa118ef3f92e2148995cc0"
CHECKOUT_ACTION_SHA = "11d5960a326750d5838078e36cf38b85af677262"
REVIEWED_SOURCE_TREE = "22fcad314be613ac07479a3e9d47bb9e4ebf8f37"
HISTORICAL_RECIPE = "3bf8c767852635bdb0653f4afdfdcb5e61cb88ec8e88d5510328aba4ade78a6b"
EVIDENCE_SHA256 = "69c557df325893c04de06e29561c6d5934c21c05d3391e0bb7dead48b7d547a8"
OS_CONFIGS = {(os_name, cfg) for os_name in ("ubuntu-latest", "windows-latest")
              for cfg in ("Debug", "Release")}
NEW_COMPONENTS = ["serial", "recovery-faults", "durable-cli", "serial-fault-gate",
                  "serial-crash", "serial-group", "concurrent"]
PREVIOUS_STEPS = {"Checkout exact commit", "Verify checked-out commit", "Configure",
                  "Build", "Verify CTest registration", "Test"}
# Explicit non-standalone build paths and reviewed non-build metadata. Any
# other tracked path outside the complete component closure universe is
# unclassified and requires a full historical standalone fallback.
NON_STANDALONE_PATHS = {
    ".gitignore", "AGENTS.md", "README.md", "CMakeLists.txt",
    ".github/workflows/ci.yml", "ci/standalone-evidence.json",
    "ci/verify_standalone_evidence.py", "tests/foundation_smoke.cpp",
    "docs/ARCHITECTURE.md", "docs/DURABILITY.md", "docs/PROJECT_CONTEXT.md",
    "docs/PROTOCOL.md", "docs/ROADMAP.md", "docs/TASKS.md",
    "docs/VALIDATION.md", "docs/WORKFLOW.md",
}


DOMAIN = "domain_unit domain_property domain_allocation_failure".split()
WAL = ("wal_codec.crc wal_codec.goldens wal_codec.prefixes wal_codec.corruption "
       "wal_codec.semantic wal_codec.boundaries wal_codec.stream").split()
PLATFORM = ["durable_file_native"]
FILE_OPS = PLATFORM + ["file_ops_native"]
QUEUE = DOMAIN + ["admission_queue_unit", "admission_queue_allocation"]
JOURNAL = WAL + FILE_OPS + (
    "journal.lifecycle journal.preflight journal.recovery journal.faults").split()
PROTOCOL = DOMAIN + ["protocol_unit", "protocol_fuzz"]
FAULT = FILE_OPS + (
    "fault_file.forward fault_file.writes fault_file.reads fault_file.effects "
    "fault_file.close fault_file.mismatch fault_file.limits fault_file.barrier").split()
LINES = ["line_reader_unit"]
MEMORY = PROTOCOL + LINES + ["memory_cli_streams", "memory_cli_subprocess"]
RECOVERY = DOMAIN + JOURNAL + [
    "recovery.native_history", "recovery.truncations", "recovery.corruption", "recovery.limits"]
# Explicit fallback inventory, independent of evidence file contents. The
# dependency lists are the exact reviewed standalone CMake relationships.
HISTORICAL = {
    "domain": ("src/domain", DOMAIN, []),
    "wal-codec": ("src/storage/codec", WAL, []),
    "durable-file": ("src/storage/platform", PLATFORM, []),
    "file-ops": ("src/storage/file_ops", FILE_OPS, ["durable-file"]),
    "admission-queue": ("src/engine/queue", QUEUE, ["domain"]),
    "journal": ("src/storage/journal", JOURNAL,
                ["wal-codec", "durable-file", "file-ops"]),
    "protocol": ("src/transport/json", PROTOCOL, ["domain"]),
    "fault-file": ("tests/support/fault_file", FAULT, ["durable-file", "file-ops"]),
    "line-reader": ("src/transport/lines", LINES, []),
    "memory-cli": ("apps/ledgerctl_memory", MEMORY, ["protocol", "line-reader"]),
    "recovery": ("src/storage/recovery", RECOVERY,
                 ["domain", "wal-codec", "durable-file", "file-ops", "journal"]),
}
HISTORY_KEYS = {name: ("int01d" if name in {"line-reader", "memory-cli", "recovery"}
                       else "int01c") for name in HISTORICAL}


def need(condition, reason):
    if not condition:
        raise ValueError(reason)


def path_key(raw):
    need(isinstance(raw, str) and raw, "invalid closure path")
    path = PurePosixPath(raw)
    need(not path.is_absolute() and ".." not in path.parts
         and "." not in path.parts and path.as_posix() == raw
         and "\\" not in raw and all(ord(ch) >= 32 and ord(ch) != 127 for ch in raw),
         f"noncanonical closure path: {raw!r}")
    return raw


def parse_git_entries(raw, historical=False):
    entries = {}
    for line in raw.split(b"\0"):
        if not line:
            continue
        meta, name = line.decode("utf-8").split("\t", 1)
        if historical:
            mode, kind, blob = meta.split()
            need(kind == "blob", "historical non-blob entry")
        else:
            mode, blob, stage = meta.split()
            need(stage == "0", "ambiguous Git index")
        need(name not in entries and mode in ("100644", "100755")
             and re.fullmatch(r"[0-9a-f]{40}", blob), "invalid tracked blob entry")
        entries[path_key(name)] = {"path": name, "mode": mode, "blob": blob}
    return entries


def git_index():
    return parse_git_entries(subprocess.check_output(["git", "ls-files", "-s", "-z"]))


def historical_index(key):
    # Full history is fetched by the aggregate checkout; missing historical
    # objects or a non-ancestor cannot be treated as reusable evidence.
    commit, tree_pin, _, _, _ = HISTORY_PINS[key]
    subprocess.run(["git", "merge-base", "--is-ancestor", commit, "HEAD"],
                   check=True)
    tree = subprocess.check_output(
        ["git", "rev-parse", commit + "^{tree}"], text=True).strip()
    need(tree == tree_pin, "historical tree pin mismatch")
    return parse_git_entries(subprocess.check_output(
        ["git", "ls-tree", "-rz", "--full-tree", commit]), historical=True)


def closure_paths(name, components, index, shared_paths, visiting=None):
    if visiting is None:
        visiting = set()
    need(name not in visiting, "cyclic build dependency")
    visiting = visiting | {name}
    item = components[name]
    paths = set()
    for path in shared_paths + item["owned_files"] + item["header_only_paths"]:
        path = path_key(path)
        need(path in index, f"missing tracked closure file {path}")
        paths.add(path)
    for directory in item["owned_dirs"]:
        prefix = path_key(directory) + "/"
        matches = {path for path in index if path.startswith(prefix)}
        need(bool(matches), f"missing tracked closure directory {directory}")
        paths.update(matches)
    for dep in item["build_dependencies"]:
        paths.update(closure_paths(dep, components, index, shared_paths, visiting))
    return paths


def verify_path_universe(names, components, index, shared_paths):
    # Cover every actual tracked build input by an explicit component-owned
    # directory/file or reviewed shared path. Missing expected inputs are
    # diagnosed per-component by closure_paths, permitting precise fallback.
    covered = {path_key(path) for path in shared_paths}
    for name in names:
        item = components[name]
        covered.update(path_key(path) for path in item["owned_files"] + item["header_only_paths"])
        for directory in item["owned_dirs"]:
            prefix = path_key(directory) + "/"
            covered.update(path for path in index if path.startswith(prefix))
    unknown = set(index) - covered - NON_STANDALONE_PATHS
    need(not unknown, "unclassified tracked path(s): " + ", ".join(sorted(unknown)))


def closure_digest(entries):
    data = "".join(f"{e['path']}\t{e['mode']}\t{e['blob']}\n" for e in entries)
    return hashlib.sha256(data.encode("utf-8")).hexdigest()


def read_cache(path):
    result = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.startswith(("#", "//")) or "=" not in line or ":" not in line:
            continue
        key_type, value = line.split("=", 1)
        key = key_type.split(":", 1)[0]
        result[key] = value
    return result


def detect_profile(build, config):
    cache = read_cache(build / "CMakeCache.txt")
    compiler_files = list((build / "CMakeFiles").glob("*/CMakeCXXCompiler.cmake"))
    need(len(compiler_files) == 1, "cannot uniquely identify configured C++ compiler")
    metadata = compiler_files[0].read_text(encoding="utf-8")

    def compiler_field(name):
        match = re.search(r'^set\(' + name + r' "([^"]+)"\)', metadata, re.MULTILINE)
        need(match is not None, f"missing configured {name}")
        return match.group(1)

    cmake = subprocess.check_output(["cmake", "--version"], text=True).splitlines()[0]
    version = re.fullmatch(r"cmake version (\S+)", cmake)
    need(version is not None, "cannot identify CMake version")
    overrides = {key: os.environ[key] for key in
                 ("CC", "CXX", "CFLAGS", "CXXFLAGS", "CMAKE_GENERATOR",
                  "CMAKE_GENERATOR_PLATFORM", "CMAKE_GENERATOR_TOOLSET",
                  "CMAKE_TOOLCHAIN_FILE", "CMAKE_PREFIX_PATH") if os.environ.get(key)}
    for key in ("CMAKE_TOOLCHAIN_FILE", "CMAKE_GENERATOR_PLATFORM",
                "CMAKE_GENERATOR_TOOLSET"):
        if cache.get(key):
            overrides["cache:" + key] = cache[key]

    return {
        "runner_os": os.environ.get("RUNNER_OS"),
        "image_os": os.environ.get("ImageOS"),
        "image_version": os.environ.get("ImageVersion"),
        "compiler_id": compiler_field("CMAKE_CXX_COMPILER_ID"),
        "compiler_version": compiler_field("CMAKE_CXX_COMPILER_VERSION"),
        "cmake_version": version.group(1),
        "generator": cache.get("CMAKE_GENERATOR"),
        "build_type": cache.get("CMAKE_BUILD_TYPE"),
        "build_testing": cache.get("BUILD_TESTING"),
        "cxx_flags": cache.get("CMAKE_CXX_FLAGS"),
        "cxx_config_flags": cache.get("CMAKE_CXX_FLAGS_" + config.upper()),
        "overrides": overrides,
        "configure_flags": ["-DCMAKE_BUILD_TYPE=" + config, "-DBUILD_TESTING=ON"],
    }


def all_fallback(reason):
    return {name: reason for name in HISTORICAL}, {}


def verify_common(evidence, profile, os_name, config):
    need(evidence["schema"] == 3 and evidence["gate"] == "LF-INT-03"
         and evidence["candidate_source_tree"] == REVIEWED_SOURCE_TREE
         and evidence["current_checkout"]["action_sha"] == CHECKOUT_ACTION_SHA
         and evidence["current_checkout"]["persist_credentials"] is False
         and evidence["selected_standalone"] == NEW_COMPONENTS
         and set(evidence["historicals"]) == set(HISTORY_PINS),
         "unexpected evidence schema or selected components")
    need(evidence["shared_paths"] == [".gitattributes"], "shared closure policy changed")
    expected = evidence["image_profiles"][os_name]
    need(profile["runner_os"] == ("Linux" if os_name == "ubuntu-latest" else "Windows"),
         "runner OS does not match matrix")
    need(profile["image_version"] and profile["image_version"] == expected["image_version"],
         "runner image version differs or unknown")
    need(profile["compiler_id"] == expected["compiler_id"]
         and profile["compiler_version"] == expected["compiler_version"]
         and profile["cmake_version"] == expected["cmake_expected"]
         and profile["generator"] == expected["generator_expected"],
         "compiler/CMake/default generator differs or unknown")
    need(profile["build_type"] == config and profile["build_testing"] == "ON"
         and isinstance(profile["cxx_flags"], str)
         and isinstance(profile["cxx_config_flags"], str)
         and not profile["overrides"], "configure flags/toolchain override uncertain")
    # Historical command had no flag overrides; exact image/CMake source
    # determines default cache flags. Compare measured current flags rather
    # than guessing. GNU v4.5.1 Modules/Compiler/GNU.cmake; Windows-MSVC
    # v4.5.0 Modules/Platform/Windows-MSVC.cmake, min3.20 policies CMP0091,
    # CMP0092, CMP0117 NEW; CMP0141 and CMP0184 OLD defaults. The original
    # logs did not print cache flags; conservative fallback on any difference.
    expected_base = "" if os_name == "ubuntu-latest" else "/DWIN32 /D_WINDOWS /EHsc"
    expected_config = ({"Debug": "-g", "Release": "-O3 -DNDEBUG"}
                       if os_name == "ubuntu-latest" else
                       {"Debug": "/Zi /Ob0 /Od /RTC1", "Release": "/O2 /Ob2 /DNDEBUG"})[config]
    need(profile["cxx_flags"].split() == expected_base.split()
         and profile["cxx_config_flags"].split() == expected_config.split(),
         "measured CXX cache flags differ from proven default toolchain recipe")
    return expected


def verify_history(key, evidence, components, index):
    commit, tree, run_id, workflow, jobs = HISTORY_PINS[key]
    historical = evidence["historicals"][key]
    need(historical["commit"] == commit and historical["tree"] == tree
         and historical["run_id"] == run_id and historical["workflow_blob"] == workflow
         and historical["all_jobs"] == jobs and historical["all_jobs_success"] is True
         and historical["all_standalone_exact_head"] is True
         and historical["checkout_resolved_commit"] == CHECKOUT_ACTION_SHA,
         "historical run identity/success unproven")
    # All historical direct job logs measured exactly the currently pinned
    # official checkout v4 commit. The current workflow pin also disables
    # credential persistence; this has no effect on the offline build/test
    # input, because exact commit and tracked closure remain identical.
    # An unverified or different action SHA must force a fresh native run.
    recipe_bytes = json.dumps(historical["recipe"], sort_keys=True,
                              separators=(",", ":")).encode("utf-8")
    need(hashlib.sha256(recipe_bytes).hexdigest() == historical["recipe_sha256"]
         == HISTORICAL_RECIPE, "historical build/test recipe changed")
    need(index[".github/workflows/ci.yml"]["blob"] == workflow,
         "historical CI recipe blob changed")
    names = [name for name in HISTORICAL if key == "int01d" or HISTORY_KEYS[name] == key]
    verify_path_universe(names, components, index, evidence["shared_paths"])
    return historical


def select_rechecks(evidence, index, old_indices, profile, os_name, config):
    """Return fallback reasons and reused prior job IDs; never assume missing evidence."""
    try:
        expected_profile = verify_common(evidence, profile, os_name, config)
        entries = evidence["components"]
        components = {item["name"]: item for item in entries}
        need(len(components) == len(entries)
             and set(components) == set(HISTORICAL) | set(NEW_COMPONENTS),
             "component universe differs from explicit policy")
        need(index[".github/workflows/ci.yml"]["blob"] == CURRENT_WORKFLOW,
             "reviewed current CI recipe blob changed")
        verify_path_universe(components, components, index, evidence["shared_paths"])
    except (ValueError, KeyError, TypeError, AttributeError) as error:
        return all_fallback(str(error))

    histories = {}
    history_errors = {}
    for key in HISTORY_PINS:
        try:
            histories[key] = verify_history(key, evidence, components, old_indices[key])
        except (ValueError, KeyError, TypeError, AttributeError) as error:
            history_errors[key] = str(error)

    fallback = {}
    reused = {}
    all_job_ids = set()
    for name, (path, tests, deps) in HISTORICAL.items():
        try:
            item = components[name]
            key = HISTORY_KEYS[name]
            need(key not in history_errors, "historical evidence unavailable: " + history_errors.get(key, ""))
            historical = histories[key]
            old_index = old_indices[key]
            need(item["history_key"] == key and item["mode"] == "reuse" and item["configure_path"] == path
                 and sorted(item["expected_tests"]) == sorted(tests)
                 and sorted(item["build_dependencies"]) == sorted(deps),
                 "standalone scope/dependencies/test names changed")
            paths = closure_paths(name, components, index, evidence["shared_paths"])
            old_paths = closure_paths(name, components, old_index, evidence["shared_paths"])
            current = [index[path] for path in sorted(paths)]
            previous = [old_index[path] for path in sorted(old_paths)]
            recorded = sorted(item["closure_entries"], key=lambda e: e["path"])
            need(current == recorded == previous
                 and closure_digest(current) == item["closure_sha256"],
                 "transitive tracked closure changed or historical pin differs")
            prior = item["prior_jobs"]
            need(len(prior) == 4 and {(job["os"], job["config"]) for job in prior} == OS_CONFIGS,
                 "missing/duplicate historical matrix jobs")
            for job in prior:
                job_id = job["job_id"]
                need(isinstance(job_id, int) and job_id > 0 and job_id not in all_job_ids,
                     "missing/repeated historical job identity")
                all_job_ids.add(job_id)
                need(job["head_sha"] == historical["commit"] and job["success"] is True
                     and job["checkout_action_sha"] == CHECKOUT_ACTION_SHA
                     and sorted(job["expected_tests"]) == sorted(tests)
                     and job["registered_count"] == len(tests) == job["passed_count"]
                     and set(job["steps_verified"]) == PREVIOUS_STEPS
                     and job["job_url"] ==
                     f"https://github.com/timspam556-debug/LedgerForge/actions/runs/{historical['run_id']}/job/{job_id}",
                     "historical exact-head job/test evidence insufficient")
                recipe = historical["recipe"]
                need(job["configure"] == recipe["configure"].format(
                         configure_path=path, config=job["config"])
                     and job["build"] == recipe["build"].format(config=job["config"])
                     and job["ctest"] == recipe["test"].format(config=job["config"]),
                     "standalone configure/build/test invocation changed")
            job = next(job for job in prior if job["os"] == os_name and job["config"] == config)
            need(job["image_version"] == expected_profile["image_version"]
                 and job["compiler_id"] == profile["compiler_id"]
                 and job["compiler_version"] == profile["compiler_version"]
                 and job["cmake_expected"] == profile["cmake_version"]
                 and job["generator_observed"] == expected_profile["generator_observed"],
                 "historical matrix job profile not equivalent")
            reused[name] = job["job_id"]
        except (ValueError, KeyError, TypeError, AttributeError, StopIteration) as error:
            fallback[name] = str(error)

    # Recheck reverse standalone build dependencies even when the changed
    # dependency's own bytes happen to match but its evidence is unavailable.
    changed = True
    while changed:
        changed = False
        for name, (_, _, deps) in HISTORICAL.items():
            inherited = sorted(set(deps) & fallback.keys())
            if name not in fallback and inherited:
                fallback[name] = "reverse dependency recheck: " + ", ".join(inherited)
                reused.pop(name, None)
                changed = True
    return fallback, reused


def run(cmd):
    print("+", subprocess.list2cmdline(cmd), flush=True)
    subprocess.run(cmd, check=True)


def standalone_fallback(name, config):
    path, tests, _ = HISTORICAL[name]
    build = str(Path("build-standalone-fallback") / name)
    need(not Path(build).exists(), "fallback build directory already exists")
    run(["cmake", "-S", path, "-B", build,
         "-DCMAKE_BUILD_TYPE=" + config, "-DBUILD_TESTING=ON"])
    run(["cmake", "--build", build, "--config", config, "--parallel"])
    output = subprocess.check_output(
        ["ctest", "--test-dir", build, "-C", config, "--show-only=json-v1"],
        text=True)
    names = [test["name"] for test in json.loads(output)["tests"]]
    print(f"Fallback {name} registered {len(names)} tests: {sorted(names)}", flush=True)
    need(sorted(names) == sorted(tests), "fallback CTest registration mismatch")
    run(["ctest", "--test-dir", build, "-C", config,
         "--output-on-failure", "--no-tests=error"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--os", required=True, choices=["ubuntu-latest", "windows-latest"])
    parser.add_argument("--config", required=True, choices=["Debug", "Release"])
    parser.add_argument("--aggregate-build", required=True, type=Path)
    args = parser.parse_args()
    # The exact checked-out reviewed commit is asserted by the preceding CI
    # step. Refuse running evidence or tests on dirty tracked source.
    run(["git", "diff", "--quiet", "HEAD", "--"])
    try:
        # Checkout may normalize LF to CRLF on Windows. The reviewed hash
        # binds exact committed blob bytes, never platform text conversion.
        evidence_bytes = subprocess.check_output(
            ["git", "show", "HEAD:ci/standalone-evidence.json"])
        need(hashlib.sha256(evidence_bytes).hexdigest() == EVIDENCE_SHA256,
             "standalone evidence is not the exact reviewed manifest")
        evidence = json.loads(evidence_bytes.decode("utf-8"))
        profile = detect_profile(args.aggregate_build, args.config)
        index = git_index()
        old_indices = {}
        for key in HISTORY_PINS:
            try:
                old_indices[key] = historical_index(key)
            except (ValueError, OSError, subprocess.SubprocessError) as error:
                print(f"Historical Git evidence unavailable for {key}: {error}", flush=True)
        print("Current configured profile:", json.dumps(profile, sort_keys=True), flush=True)
        fallback, reused = select_rechecks(evidence, index, old_indices, profile, args.os, args.config)
    except (ValueError, OSError, subprocess.SubprocessError, KeyError, TypeError) as error:
        fallback, reused = all_fallback(f"evidence/profile unavailable: {error}")
    for name, job_id in sorted(reused.items()):
        print(f"Reused historical {name} {args.os}/{args.config}: "
              f"run {HISTORY_PINS[HISTORY_KEYS[name]][2]}, job {job_id}, exact closure/profile/recipe.", flush=True)
    for name, reason in fallback.items():
        print(f"Native standalone fallback {name}: {reason}", flush=True)
        standalone_fallback(name, args.config)
    print(f"Standalone guard: {len(reused)} verified historical reuse, "
          f"{len(fallback)} fresh fallback(s); 7 components run explicit jobs.", flush=True)


if __name__ == "__main__":
    main()
