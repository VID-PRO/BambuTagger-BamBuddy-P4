#!/usr/bin/env python3
"""Generate firmware/simulator permission data from the upstream cache.

Reads the pinned upstream tree under ``.upstream/bambuddy`` (populated by
``scripts/import_upstream.py import``):

- ``backend/app/core/permissions.py`` -> ``Permission`` enum, ``DEFAULT_GROUPS``
  and ``PERMISSION_CATEGORIES``
- ``backend/app/core/auth.py`` -> ``_APIKEY_SCOPE_BY_PERMISSION``

and writes two files (atomically) that are embedded into the ESP32-P4 firmware
and read by the host simulator:

- ``components/bam_auth/default_groups.json`` — system groups with permissions
- ``components/bam_auth/permissions.json`` — all permissions, categorized
  label list for ``GET /api/v1/groups/permissions`` and the API-key scope map
  (permission -> required ``can_*`` flags)

    python scripts/gen_default_groups.py
"""
from __future__ import annotations

import ast
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
UPSTREAM_APP = ROOT / ".upstream" / "bambuddy" / "backend" / "app"
UPSTREAM_PERMISSIONS = UPSTREAM_APP / "core" / "permissions.py"
UPSTREAM_CORE_AUTH = UPSTREAM_APP / "core" / "auth.py"
OUT_DIR = ROOT / "components" / "bam_auth"
GROUPS_OUT_PATH = OUT_DIR / "default_groups.json"
PERMISSIONS_OUT_PATH = OUT_DIR / "permissions.json"

# Mirrors _PERMISSION_LABEL_OVERRIDES in upstream api/routes/groups.py.
_LABEL_OVERRIDES = {
    "USERS_READ_SLIM": "List User Names (id + username only)",
    "QUEUE_START_UNREVIEWED": "Print Without Review (else jobs wait for someone to start them)",
    "THREEDFP_AUTH": "Connect 3D Filament Profiles and look up filaments",
}


def _write_json_atomic(path: Path, data: object) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    with tmp.open("w", encoding="utf-8", newline="\n") as fh:
        json.dump(data, fh, indent=2, ensure_ascii=False)
        fh.write("\n")
    tmp.replace(path)


def _permission_members(tree: ast.Module) -> dict[str, str]:
    members: dict[str, str] = {}
    for node in tree.body:
        if isinstance(node, ast.ClassDef) and node.name == "Permission":
            for stmt in node.body:
                if isinstance(stmt, ast.Assign) and len(stmt.targets) == 1:
                    target = stmt.targets[0]
                    if isinstance(target, ast.Name) and isinstance(stmt.value, ast.Constant):
                        if isinstance(stmt.value.value, str):
                            members[target.id] = stmt.value.value
    if not members:
        raise SystemExit("Permission enum values not found in upstream permissions.py")
    return members


def _perm_ref(node: ast.AST, members: dict[str, str], member_to_value: dict[str, str]) -> str:
    if (
        isinstance(node, ast.Attribute)
        and node.attr == "value"
        and isinstance(node.value, ast.Attribute)
        and isinstance(node.value.value, ast.Name)
        and node.value.value.id == "Permission"
    ):
        name = node.value.attr
        if name not in member_to_value:
            raise SystemExit(f"Unknown Permission member: {name}")
        return member_to_value[name]
    if (
        isinstance(node, ast.Attribute)
        and isinstance(node.value, ast.Name)
        and node.value.id == "Permission"
    ):
        name = node.attr
        if name not in member_to_value:
            raise SystemExit(f"Unknown Permission member: {name}")
        return member_to_value[name]
    if isinstance(node, ast.Constant) and isinstance(node.value, str):
        return node.value
    raise SystemExit(f"Unsupported permission reference: {ast.dump(node)[:140]}")


def _list_assignments(tree: ast.Module) -> dict[str, ast.AST]:
    out: dict[str, ast.AST] = {}
    for node in tree.body:
        if isinstance(node, ast.Assign):
            for target in node.targets:
                if isinstance(target, ast.Name):
                    out[target.id] = node.value
        elif isinstance(node, ast.AnnAssign) and isinstance(node.target, ast.Name) and node.value is not None:
            out[node.target.id] = node.value
    return out


def _permission_values(tree: ast.Module) -> list[str]:
    values: list[str] = []
    for node in tree.body:
        if isinstance(node, ast.ClassDef) and node.name == "Permission":
            for stmt in node.body:
                if isinstance(stmt, ast.Assign) and len(stmt.targets) == 1:
                    target = stmt.targets[0]
                    if isinstance(target, ast.Name) and isinstance(stmt.value, ast.Constant):
                        if isinstance(stmt.value.value, str):
                            values.append(stmt.value.value)
    return values


def _eval_permission_list(
    node: ast.AST, all_permissions: list[str], member_to_value: dict[str, str]
) -> list[str]:
    if isinstance(node, ast.Name) and node.id == "ALL_PERMISSIONS":
        return list(all_permissions)
    if isinstance(node, (ast.List, ast.Tuple)):
        return [_perm_ref(elt, {}, member_to_value) for elt in node.elts]
    raise SystemExit(f"Unsupported permissions expression: {ast.dump(node)[:140]}")


def build_groups(tree: ast.Module) -> dict[str, dict[str, object]]:
    member_to_value = _permission_members(tree)
    all_permissions = _permission_values(tree)
    assigns = _list_assignments(tree)
    groups_node = assigns.get("DEFAULT_GROUPS")
    if groups_node is None or not isinstance(groups_node, ast.Dict):
        raise SystemExit("DEFAULT_GROUPS not found in upstream permissions.py")

    groups: dict[str, dict[str, object]] = {}
    for key_node, value_node in zip(groups_node.keys, groups_node.values):
        if not isinstance(key_node, ast.Constant) or not isinstance(key_node.value, str):
            continue
        if not isinstance(value_node, ast.Dict):
            continue
        entry: dict[str, object] = {}
        for k_node, v_node in zip(value_node.keys, value_node.values):
            if not isinstance(k_node, ast.Constant) or not isinstance(k_node.value, str):
                continue
            key = k_node.value
            if key == "description" and isinstance(v_node, ast.Constant):
                entry["description"] = str(v_node.value)
            elif key == "is_system" and isinstance(v_node, ast.Constant):
                entry["is_system"] = bool(v_node.value)
            elif key == "permissions":
                entry["permissions"] = _eval_permission_list(v_node, all_permissions, member_to_value)
        if "permissions" not in entry:
            raise SystemExit(f"Group {key_node.value} has no resolvable permissions")
        groups[key_node.value] = entry
    if "Administrators" not in groups:
        raise SystemExit("Administrators group missing in upstream DEFAULT_GROUPS")
    return groups


def _permission_label(member: str, value: str) -> str:
    if member in _LABEL_OVERRIDES:
        return _LABEL_OVERRIDES[member]
    parts = value.split(":")
    if len(parts) == 2:
        resource, action = parts
        resource = resource.replace("_", " ").title()
        action = action.replace("_", " ").title()
        return f"{action} {resource}"
    return value


def build_permissions(tree: ast.Module, auth_tree: ast.Module) -> dict[str, object]:
    member_to_value = _permission_members(tree)
    value_to_member = {v: k for k, v in member_to_value.items()}
    all_permissions = _permission_values(tree)
    assigns = _list_assignments(tree)

    categories_node = assigns.get("PERMISSION_CATEGORIES")
    if categories_node is None or not isinstance(categories_node, ast.Dict):
        raise SystemExit("PERMISSION_CATEGORIES not found in upstream permissions.py")
    categories: list[dict[str, object]] = []
    seen_categories: set[str] = set()
    for name_node, list_node in zip(categories_node.keys, categories_node.values):
        if not isinstance(name_node, ast.Constant) or not isinstance(name_node.value, str):
            continue
        if not isinstance(list_node, (ast.List, ast.Tuple)):
            continue
        name = name_node.value
        entries: list[dict[str, str]] = []
        for elt in list_node.elts:
            ref_name = elt.attr if isinstance(elt, ast.Attribute) and isinstance(elt.value, ast.Name) else None
            value = _perm_ref(elt, member_to_value, member_to_value)
            member = ref_name if ref_name else value_to_member.get(value, value)
            entries.append({"value": value, "label": _permission_label(member, value)})
        categories.append({"name": name, "permissions": entries})
        seen_categories.add(name)

    # API-key scope map: permission value -> list of required can_* boolean flags.
    scopes_node = _list_assignments(auth_tree).get("_APIKEY_SCOPE_BY_PERMISSION")
    if scopes_node is None or not isinstance(scopes_node, ast.Dict):
        raise SystemExit("_APIKEY_SCOPE_BY_PERMISSION not found in upstream core/auth.py")
    api_key_scopes: dict[str, list[str]] = {}
    for key_node, value_node in zip(scopes_node.keys, scopes_node.values):
        perm_value = _perm_ref(key_node, member_to_value, member_to_value)
        flags: list[str] = []
        if isinstance(value_node, ast.Constant) and isinstance(value_node.value, str):
            flags = [value_node.value]
        elif isinstance(value_node, (ast.Tuple, ast.List)):
            for item in value_node.elts:
                if not isinstance(item, ast.Constant) or not isinstance(item.value, str):
                    raise SystemExit(f"Unsupported API-key scope value: {ast.dump(item)[:100]}")
                flags.append(item.value)
        else:
            raise SystemExit(f"Unsupported API-key scope value: {ast.dump(value_node)[:100]}")
        api_key_scopes[perm_value] = flags

    return {
        "all_permissions": all_permissions,
        "categories": categories,
        "api_key_scopes": api_key_scopes,
    }


def main() -> int:
    if not UPSTREAM_PERMISSIONS.exists() or not UPSTREAM_CORE_AUTH.exists():
        raise SystemExit(
            f"Missing upstream cache files under {UPSTREAM_APP}\n"
            "Run: python scripts/import_upstream.py import --ref main"
        )
    perm_tree = ast.parse(UPSTREAM_PERMISSIONS.read_text(encoding="utf-8"))
    auth_tree = ast.parse(UPSTREAM_CORE_AUTH.read_text(encoding="utf-8"))

    groups = build_groups(perm_tree)
    _write_json_atomic(GROUPS_OUT_PATH, groups)
    counts = ", ".join(f"{name}={len(g['permissions'])}" for name, g in groups.items())
    print(f"Wrote {GROUPS_OUT_PATH.relative_to(ROOT)} ({counts})")

    permissions = build_permissions(perm_tree, auth_tree)
    _write_json_atomic(PERMISSIONS_OUT_PATH, permissions)
    print(
        f"Wrote {PERMISSIONS_OUT_PATH.relative_to(ROOT)} "
        f"({len(permissions['all_permissions'])} permissions, "
        f"{len(permissions['categories'])} categories, "
        f"{len(permissions['api_key_scopes'])} API-key scope mappings)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
