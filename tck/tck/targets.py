"""Resolve and stage build inputs for the bundled Kova driver bindings."""

from dataclasses import dataclass, field
import json
import os
from pathlib import Path
import shutil

from .models import PROTOCOLS, ROOT
from .validator import SchemaError

BUILTIN_RUNNER = ROOT / "runners/kova/src/main.kova"
RUNTIME_ADAPTER = ROOT.parent / "tests/support/tck_runtime.kova"
PACKAGE_NAMESPACES = ("std", "x")
SQL_DRIVERS = {"x.pg", "x.redis", "x.mysql", "x.sqlite"}


@dataclass(frozen=True)
class Target:
    name: str
    kova_root: Path
    kova: Path
    kova_runner: Path
    go_runner: Path
    driver_packages: dict[str, str]
    kova_data_root: Path | None = None
    package_roots: dict[str, Path] = field(default_factory=dict)

    @property
    def resolved_package_roots(self) -> dict[str, Path]:
        x_checkout = self.kova_data_root or self.kova_root
        return {"std": self.kova_root / "std", "x": x_checkout / "x"} | self.package_roots

    def missing_packages(self, protocol=None):
        roots = self.resolved_package_roots
        packages = [self.driver_packages[protocol]] if protocol else list(self.driver_packages.values())
        if SQL_DRIVERS.intersection(packages):
            packages.append("x.sql")

        missing = []
        for package in packages:
            namespace, _, name = package.partition(".")
            if not (roots[namespace] / name / f"{name}.kova").is_file():
                missing.append(package)
        return missing

    def stage_kova_runner(self, directory, protocol):
        for name, bundled in self.resolved_package_roots.items():
            staged = directory / name
            if bundled.is_dir() and not staged.is_symlink():
                staged.symlink_to(bundled, target_is_directory=True)
        if self.kova_runner != BUILTIN_RUNNER:
            return self.kova_runner

        source_dir = directory / "src"
        if not source_dir.is_dir():
            shutil.copy2(self.kova_runner.parents[1] / "mod.kova", directory)
            shutil.copytree(self.kova_runner.parent, source_dir)
            shutil.copy2(RUNTIME_ADAPTER, source_dir / "runtime_abi.kova")
        return source_dir / f"entry_{protocol}.kova"


def _path(value, base=ROOT, *, executable=False):
    path = Path(os.path.expandvars(value)).expanduser()
    if executable and not path.is_absolute() and len(path.parts) == 1:
        found = shutil.which(value)
        if found:
            return Path(found).absolute()
    return (base / path).resolve()


def _package_root_path(value, field_name, base, kova_root, kova_data_root=None):
    if not isinstance(value, str) or not value.strip() or "\x00" in value:
        raise ValueError(f"{field_name} must be a non-empty path string")
    if "${kova_data_root}" in value:
        if kova_data_root is None:
            raise ValueError(f"{field_name} requires kova_data_root or TCK_KOVA_DATA_ROOT")
        value = value.replace("${kova_data_root}", str(kova_data_root))
    return _path(value.replace("${kova_root}", str(kova_root)), base)


def resolve_target(name=None, kova=None):
    config = Path(os.environ.get("TCK_TARGETS_FILE", ROOT / "tck.targets.json")).expanduser().resolve()
    try:
        document = json.loads(config.read_text(encoding="utf-8"))
        if document["schema_version"] != "1.0":
            raise ValueError("expected schema_version 1.0")
        name = name or os.environ.get("TCK_DRIVER_TARGET") or document["default"]
        bindings = document["targets"]
        if name not in bindings:
            raise SchemaError(f"unknown driver target {name!r}")
        binding = bindings[name]
        root = _path(os.environ.get("TCK_KOVA_ROOT") or binding["kova_root"], config.parent)
        data_root = None
        if "kova_data_root" in binding:
            data_root = _package_root_path(binding["kova_data_root"], "kova_data_root", config.parent, root)
        if data_override := os.environ.get("TCK_KOVA_DATA_ROOT"):
            data_root = _package_root_path(data_override, "TCK_KOVA_DATA_ROOT", config.parent, root)
        namespaces = binding.get("package_roots", {})
        if not isinstance(namespaces, dict) or namespaces.keys() - PACKAGE_NAMESPACES:
            raise ValueError("package_roots must be an object with only 'std' and/or 'x' keys")
        package_roots = {
            namespace: _package_root_path(value, f"package_roots.{namespace}", config.parent, root, data_root)
            for namespace, value in namespaces.items()
        }
        compiler_override = kova or os.environ.get("TCK_KOVA_BIN") or os.environ.get("KOVA_BIN")
        compiler = compiler_override or binding["kova"].replace("${kova_root}", str(root))
        packages = binding.get("driver_packages", {})
        if not isinstance(packages, dict) or any(
            protocol not in PROTOCOLS
            or protocol == "http" or package != f"x.{protocol}"
            for protocol, package in packages.items()
        ):
            raise ValueError("invalid driver_packages binding")
        return Target(
            name, root, _path(compiler, Path.cwd() if compiler_override else config.parent, executable=True),
            _path(os.environ.get("TCK_KOVA_RUNNER") or binding["kova_runner"], config.parent),
            _path(os.environ.get("TCK_GO_RUNNER") or binding["go_runner"], config.parent),
            packages, kova_data_root=data_root, package_roots=package_roots,
        )
    except SchemaError:
        raise
    except (KeyError, ValueError, TypeError, OSError) as exc:
        raise SchemaError(f"{config}: invalid target binding: {exc}") from exc
