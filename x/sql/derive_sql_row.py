#!/usr/bin/env python3
"""Generate Keel SqlRowModel implementations from a model declaration file."""

import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile


# Keep annotations inside comments, quoted strings and chars intact.
TOKENS = re.compile(
    r'//[^\n]*|/\*[\s\S]*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\''
    r'|(?P<lead>[ \t]*)@derive\s*\((?P<recipes>[^()]*)\)(?P<trail>[ \t]*\r?\n)?'
)
IMPORTS = """import std.json
import std.collections.{Vec}
import x.sql.{SqlRowModel, SqlRowField, SqlValue, ScanErr, sql_scan_value,
    sql_scan_optional, sql_json_text, sql_optional_json_text}
"""
MARKER = "sql_row_derive_marker"
MARKER_DECL = f"\n@annotation(targets: [.struct])\nstruct {MARKER} {{}}\n"


def replace_derive(source, marker):
    def replace(match):
        if match["recipes"] is None:
            return match[0]
        recipes = [item.strip() for item in match["recipes"].split(",")]
        if "SqlRow" not in recipes:
            return match[0]
        if recipes.count("SqlRow") != 1:
            raise ValueError("duplicate SqlRow recipe")
        lead = match["lead"] or ""
        trail = match["trail"] or ""
        remaining = [item for item in recipes if item and item != "SqlRow"]
        other = "@derive(" + ", ".join(remaining) + ")" if remaining else ""
        if marker and other:
            return f"{lead}{marker}\n{lead}{other}{trail}"
        if marker:
            return f"{lead}{marker}{trail}"
        if other:
            return f"{lead}{other}{trail}"
        return "" if trail else ""

    return TOKENS.sub(replace, source)


def _strip_comments(source):
    def repl(match):
        text = match[0]
        if text.startswith("//") or text.startswith("/*"):
            return re.sub(r"[^\n]", " ", text)
        return text

    return re.sub(
        r'//[^\n]*|/\*[\s\S]*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',
        repl,
        source,
    )


def _split_top_level(text, sep=","):
    parts, start, depth, in_str, esc = [], 0, 0, None, False
    for idx, ch in enumerate(text):
        if in_str:
            if esc:
                esc = False
            elif ch == "\\":
                esc = True
            elif ch == in_str:
                in_str = None
        elif ch in ('"', "'"):
            in_str = ch
        elif ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        elif ch == sep and depth == 0:
            part = text[start:idx].strip()
            if part:
                parts.append(part)
            start = idx + 1
    tail = text[start:].strip()
    if tail:
        parts.append(tail)
    return parts


def _parse_annotations(text):
    anns = []
    pos = 0
    while pos < len(text):
        match = re.match(r"\s*@([A-Za-z_][A-Za-z0-9_.]*)", text[pos:])
        if not match:
            break
        qname = match.group(1)
        pos += match.end()
        args = []
        if pos < len(text) and text[pos] == "(":
            depth, in_str, esc, start = 0, None, False, pos + 1
            while pos < len(text):
                ch = text[pos]
                if in_str:
                    if esc:
                        esc = False
                    elif ch == "\\":
                        esc = True
                    elif ch == in_str:
                        in_str = None
                elif ch in ('"', "'"):
                    in_str = ch
                elif ch == "(":
                    depth += 1
                elif ch == ")":
                    depth -= 1
                    if depth == 0:
                        raw_args = text[start:pos]
                        pos += 1
                        break
                pos += 1
            for item in _split_top_level(raw_args):
                if ":" in item:
                    k, v = item.split(":", 1)
                    args.append({"name": k.strip(), "source": v.strip()})
                else:
                    args.append({"name": "", "source": item.strip()})
        anns.append({"name": qname.rsplit(".", 1)[-1], "qualified_name": qname, "arguments": args})
    return anns, text[pos:]


def _parse_structs_from_source(source):
    clean = _strip_comments(source)
    structs = []
    pos = 0
    header_re = re.compile(
        r"(?P<anns>(?:\s*@[A-Za-z_][A-Za-z0-9_.]*(?:\([^)]*\))?)*)\s*"
        r"(?:pub\s+)?struct\s+(?P<name>[A-Za-z_][A-Za-z0-9_]*)"
        r"(?P<gen>\[[^\]]*\])?\s*\{"
    )
    while True:
        match = header_re.search(clean, pos)
        if not match:
            break
        anns, _ = _parse_annotations(match.group("anns") or "")
        body_start = match.end()
        depth, idx, in_str, esc = 1, body_start, None, False
        while idx < len(clean) and depth > 0:
            ch = clean[idx]
            if in_str:
                if esc:
                    esc = False
                elif ch == "\\":
                    esc = True
                elif ch == in_str:
                    in_str = None
            elif ch in ('"', "'"):
                in_str = ch
            elif ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
            idx += 1
        body = clean[body_start : idx - 1]
        pos = idx
        fields = []
        for raw_field in _split_top_level(body, ","):
            f_anns, rest = _parse_annotations(raw_field)
            f_match = re.match(r"\s*(?:pub\s+)?([A-Za-z_][A-Za-z0-9_]*)\s*:\s*(.+)\s*$", rest, re.S)
            if not f_match:
                continue
            fname = f_match.group(1)
            ftype = re.sub(r"\s+", " ", f_match.group(2).strip())
            fields.append({
                "name": fname,
                "type": ftype,
                "type_ref": ftype,
                "annotations": f_anns,
            })
        name = match.group("name")
        structs.append({
            "link_name": name,
            "type_ref": name,
            "is_generic": bool(match.group("gen")),
            "annotations": anns,
            "fields": fields,
        })
    return structs


def analyze(source, directory, compiler):
    with tempfile.TemporaryDirectory(
        prefix=".sql_row_probe_", dir=directory
    ) as probe_dir, tempfile.TemporaryDirectory() as scratch:
        probe = Path(probe_dir) / "sql_row_input.kova"
        probe.write_text(source, encoding="utf-8")
        evidence = Path(scratch) / "analysis.json"
        subprocess.run([compiler, "check", str(probe), f"--emit-analysis={evidence}"], check=True)
        if evidence.is_file():
            return json.loads(evidence.read_text(encoding="utf-8"))["structs"]
        return _parse_structs_from_source(source)


def field_options(field):
    for attr in field["annotations"]:
        if attr["qualified_name"] in ("x.sql.sql", "sql"):
            args = {arg["name"]: arg["source"] for arg in attr["arguments"]}
            for flag in ("flatten", "json"):
                if args.get(flag, "false") not in ("true", "false"):
                    raise ValueError(f"{field['name']}: {flag} must be a bool literal")
            return args.get("name") or args.get("column"), args.get("flatten") == "true", args.get("json") == "true"
    return None, False, False


def emit_model(model, structs):
    fields = []
    slots = []
    decodes = []

    def construct(record, ancestors):
        name = record["link_name"]
        if record["is_generic"] or name in ancestors:
            raise ValueError(f"{name}: SqlRow needs a concrete, non-recursive struct")
        members = []
        for field in record["fields"]:
            member, ty = field["name"], field["type"]
            alias, flatten, as_json = field_options(field)
            if flatten:
                nested = structs.get(field["type_ref"])
                if nested is None or alias is not None or as_json:
                    raise ValueError(f"{name}.{member}: flatten requires a struct and stands alone")
                value = construct(nested, (*ancestors, name))
            else:
                slot = len(fields)
                nullable = re.fullmatch(r"(Option|Null)\[(.+)\]", ty)
                column = alias if alias is not None else json.dumps(member)
                fields.append(f"        fields.push(SqlRowField {{ name: {column}, "
                              f"nullable: {str(bool(nullable)).lower()} }})")
                slots.append(f"        let col_{slot} = columns[{slot}]")
                cell = f"read(col_{slot})?"
                if as_json:
                    target = nullable[2] if nullable else ty
                    if nullable and nullable[1] == "Option":
                        scan = (
                            f"match sql_optional_json_text({cell})? {{ "
                            f"None => None, "
                            f"Some(text) => Some({target}.from_json(text) catch {{ return Err(ScanErr.InvalidValue) }}) }}"
                        )
                    elif nullable and nullable[1] == "Null":
                        scan = (
                            f"match sql_optional_json_text({cell})? {{ "
                            f"None => {ty}.none(), "
                            f"Some(text) => {ty}.some({target}.from_json(text) catch {{ return Err(ScanErr.InvalidValue) }}) }}"
                        )
                    else:
                        scan = f"{target}.from_json(sql_json_text({cell})?) catch {{ return Err(ScanErr.InvalidValue) }}"
                elif nullable and nullable[1] == "Option":
                    scan = f"sql_scan_optional[{nullable[2]}]({cell})?"
                elif nullable and nullable[1] == "Null":
                    scan = f"{ty}.from_option(sql_scan_optional[{nullable[2]}]({cell})?)"
                else:
                    scan = f"sql_scan_value[{ty}]({cell})?"
                value = f"field_{slot}"
                decodes.append(f"        let {value} = {scan}")
            members.append(f"{member}: {value}")
        return f"{name} {{ " + ", ".join(members) + " }"

    name = model["link_name"]
    constructor = construct(model, ())
    return "\n".join([
        f"impl SqlRowModel for {name} {{",
        "    pub fn sql_fields(mut fields: Vec[SqlRowField]) -> void {",
        *fields,
        "    }",
        "    @io",
        "    pub fn sql_decode(columns: []i64, "
        f"read: fn(i64) -> Result[SqlValue, ScanErr]) -> Result[{name}, ScanErr] {{",
        *slots,
        *decodes,
        f"        return Ok({constructor})",
        "    }",
        "}",
    ])


def insert_after_package(source, snippet):
    package = re.match(r"(?m)(?:\s*//[^\n]*\n|\s*/\*[\s\S]*?\*/)*\s*package[^\n]*\n", source)
    position = package.end() if package else 0
    return source[:position] + snippet + source[position:]


def generate(source, directory, compiler):
    marked = replace_derive(source, "@" + MARKER)
    if marked == source:
        raise ValueError("expected at least one @derive(SqlRow)")
    probe_source = insert_after_package(marked, "import std.json\n")
    declarations = analyze(probe_source + MARKER_DECL, directory, compiler)
    structs = {item["type_ref"]: item for item in declarations}
    models = [item for item in declarations
              if any(attr["name"] == MARKER for attr in item["annotations"])]
    if not models:
        raise ValueError("SqlRow derive must be attached to a struct")
    output = insert_after_package(replace_derive(source, ""), IMPORTS)
    return output.rstrip() + "\n\n// Generated by derive_sql_row.py.\n" + "\n\n".join(
        emit_model(item, structs) for item in models
    ) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="Keel model declarations with @derive(SqlRow)")
    parser.add_argument("output", type=Path, help="Keel source to compile in place of the declarations")
    parser.add_argument("--kova", "--keelc", dest="keelc", default=os.environ.get("KOVA_BIN") or os.environ.get("KEELC") or "kova")
    args = parser.parse_args()
    try:
        output = generate(args.source.read_text(encoding="utf-8"), args.source.parent, args.keelc)
        args.output.write_text(output, encoding="utf-8")
    except (ValueError, OSError, KeyError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{args.source}: {error}\n")


if __name__ == "__main__":
    main()
