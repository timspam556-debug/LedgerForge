"""Select approved standalone CMake entry points for the manual CI gate."""
import json
import os
from pathlib import Path, PurePosixPath
import re

def select(registry, request, repo_root):
    by_name = {}
    token = re.compile(r"[A-Za-z0-9][A-Za-z0-9_.-]*")
    for item in registry:
        name, path, tests = item["name"], item["path"], item["tests"]
        parts = PurePosixPath(path).parts
        test_names = tests.split()
        linux_tests = item.get("linux_tests", "").split()
        needs_sqlite = item.get("needs_sqlite", False)
        if (not token.fullmatch(name) or name == "all" or name in by_name
                or not parts or PurePosixPath(path).as_posix() != path
                or parts[0] not in {"src", "apps", "tests", "benchmarks"}
                or any(not token.fullmatch(part) or part == ".." for part in parts)
                or not (repo_root / path / "CMakeLists.txt").is_file()
                or not test_names or len(test_names) != len(set(test_names))
                or len(linux_tests) != len(set(linux_tests))
                or set(test_names) & set(linux_tests)
                or any(not token.fullmatch(test) for test in test_names + linux_tests)
                or type(needs_sqlite) is not bool):
            raise ValueError("Invalid reviewed standalone component registry")
        by_name[name] = {"name": name, "path": path, "tests": " ".join(test_names),
                         "linux_tests": " ".join(linux_tests), "needs_sqlite": needs_sqlite}
    names = list(by_name) if request.strip() == "all" else [s.strip() for s in request.split(",")]
    if not names or len(names) != len(set(names)) or any(n not in by_name for n in names):
        raise ValueError("Specify unique known component names, or all")
    return [by_name[n] for n in names]

if __name__ == "__main__":
    root = Path(__file__).resolve().parents[1]
    registry = json.loads((root / "ci/standalone-components.json").read_text(encoding="utf-8"))
    components = select(registry, os.environ["SELECTED_COMPONENTS"], root)
    with open(os.environ["GITHUB_OUTPUT"], "a", encoding="utf-8") as out:
        print("components=" + json.dumps(components, separators=(",", ":")), file=out)
    print("Selected standalone components:", ", ".join(item["name"] for item in components))
