#!/usr/bin/env python3
"""Focused tests for AssetGen policy and input validation."""

from __future__ import annotations

import importlib.util
import sys
import unittest
from pathlib import Path

sys.dont_write_bytecode = True

MODULE_PATH = Path(__file__).with_name("asset_gen.py")
SPEC = importlib.util.spec_from_file_location("asset_gen_under_test", MODULE_PATH)
if SPEC is None or SPEC.loader is None:
    raise RuntimeError(f"Unable to load AssetGen from {MODULE_PATH}")
asset_gen = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = asset_gen
SPEC.loader.exec_module(asset_gen)


def make_property() -> asset_gen.PropertyInfo:
    return asset_gen.PropertyInfo(
        name="value",
        toml_key="value",
        display_name="value",
        category="Default",
        tooltip="",
        cpp_type="uint32_t",
        offset=0,
        size=4,
        type=asset_gen.TypeDesc(category="scalar"),
    )


class AssetGenTests(unittest.TestCase):
    def test_edit_only_is_toml_only(self) -> None:
        prop = make_property()
        asset_gen.apply_property_tags(prop, ["EditOnly"], "")

        self.assertTrue(prop.serialized_toml)
        self.assertFalse(prop.serialized_flatbuffers)

    def test_transient_is_not_serialized(self) -> None:
        prop = make_property()
        asset_gen.apply_property_tags(prop, ["Transient"], "")

        self.assertFalse(prop.serialized_toml)
        self.assertFalse(prop.serialized_flatbuffers)

    def test_invalid_editor_metadata_fails_clearly(self) -> None:
        prop = make_property()
        with self.assertRaises(asset_gen.GenError):
            asset_gen.apply_property_tags(prop, ["Range(4, 1)"], "")

        with self.assertRaises(asset_gen.GenError):
            asset_gen.apply_property_tags(prop, ["Step = nan"], "")

    def test_fixed_array_requires_literal_positive_length(self) -> None:
        registry = asset_gen.TypeRegistry()
        with self.assertRaises(asset_gen.GenError):
            registry.classify("float[Count]")
        with self.assertRaises(asset_gen.GenError):
            registry.classify("float[0]")

    def test_serialize_header_has_no_flatbuffers_dependency(self) -> None:
        generated = Path(__file__).resolve().parents[3] / "inc" / "hgl" / "asset" / "generated"
        headers = sorted(generated.glob("*Serialize.gen.h"))
        if not headers:
            self.skipTest("生成产物尚未落盘")

        for header in headers:
            text = header.read_text(encoding="utf-8")
            for token in ("flatbuffers", "FlatCodec", "FbType", "Offset<"):
                self.assertNotIn(token, text, f"{header.name} 不应依赖 {token}")

    def test_schema_fingerprint_is_stable_and_covers_defaults(self) -> None:
        class Registry:
            structs = {}
            enums = {}

        def make_struct(decl: str) -> asset_gen.AssetStruct:
            info = asset_gen.AssetStruct(
                name="TestSpec", kind="struct", header="inc/test.h",
                ns="hgl::test", short_name="TestSpec", fq="hgl::test::TestSpec",
                gen_name="TestSpec",
            )
            prop = make_property()
            prop.name = "radius"
            prop.toml_key = "radius"
            prop.cpp_type = "float"
            prop.type = asset_gen.TypeDesc(category="scalar", kind="Float",
                                           cpp="float", fq="float", scalar_class="float")
            digest = asset_gen.normalized_declaration([decl], 1)
            import hashlib
            prop.declaration_digest = hashlib.sha256(digest.encode()).hexdigest()[:32]
            info.fields.append(prop)
            return info

        a = make_struct("    float radius = 0.5f;")
        b = make_struct("    float radius = 0.5f; // comment only")
        c = make_struct("    float radius = 0.75f;")
        fa = asset_gen.compute_schema_fingerprint(a, Registry())  # type: ignore[arg-type]
        fb = asset_gen.compute_schema_fingerprint(b, Registry())  # type: ignore[arg-type]
        fc = asset_gen.compute_schema_fingerprint(c, Registry())  # type: ignore[arg-type]
        self.assertEqual(fa, fb)
        self.assertNotEqual(fa, fc)
        self.assertEqual(len(fa), 32)

    def test_schema_fingerprint_covers_declaration_constants(self) -> None:
        class Registry:
            structs = {}
            enums = {}

        info = asset_gen.AssetStruct(
            name="TestSpec", kind="struct", header="inc/test.h",
            ns="hgl::test", short_name="TestSpec", fq="hgl::test::TestSpec",
            gen_name="TestSpec",
        )
        prop = make_property()
        prop.declaration_digest = "0123456789abcdef0123456789abcdef"
        prop.declaration_constants = [("kSchema", "2")]
        info.fields.append(prop)
        first = asset_gen.compute_schema_fingerprint(info, Registry())
        prop.declaration_constants = [("kSchema", "3")]
        second = asset_gen.compute_schema_fingerprint(info, Registry())
        self.assertNotEqual(first, second)

    def test_schema_fingerprint_covers_enum_meta_contract(self) -> None:
        class Registry:
            structs = {}
            enums = {}

        info = asset_gen.AssetStruct(
            name="TestSpec", kind="struct", header="inc/test.h",
            ns="hgl::test", short_name="TestSpec", fq="hgl::test::TestSpec",
            gen_name="TestSpec",
        )
        prop = make_property()
        prop.type = asset_gen.TypeDesc(category="enum", kind="Enum", cpp="TestMode",
                                       enum="TestMode")
        info.fields.append(prop)
        enum = asset_gen.EnumInfo(name="TestMode", fq="hgl::test::TestMode",
                                  values=[("A", 0)], via_enum_meta=True,
                                  contract_text='ITEM_NAME(A, "a", "desc")')
        Registry.enums["TestMode"] = enum
        first = asset_gen.compute_schema_fingerprint(info, Registry())
        enum.values = [("A", 1)]
        second = asset_gen.compute_schema_fingerprint(info, Registry())
        enum.contract_text = 'ITEM_NAME(A, "a_alias", "desc")'
        third = asset_gen.compute_schema_fingerprint(info, Registry())
        self.assertNotEqual(first, second)
        self.assertNotEqual(second, third)

    def test_meta_header_emits_schema_fingerprint(self) -> None:
        info = asset_gen.AssetStruct(
            name="TestSpec", kind="struct", header="inc/test.h",
            ns="hgl::test", short_name="TestSpec", fq="hgl::test::TestSpec",
            gen_name="TestSpec", schema_fingerprint="0123456789abcdef0123456789abcdef",
        )
        group = asset_gen.GroupConfig(
            name="Test", namespace="hgl::test", scan=[],
            serialize_header="inc/test/TestSerialize.gen.h",
            meta_header="inc/test/TestMeta.gen.h",
        )
        text = asset_gen.render_meta_header(group, [info], [])
        self.assertIn(
            'inline constexpr char kSchemaFingerprint_TestSpec[] = '
            '"0123456789abcdef0123456789abcdef";', text)

    def test_generated_dir_only_holds_meta_and_serialize(self) -> None:
        generated = Path(__file__).resolve().parents[3] / "inc" / "hgl" / "asset" / "generated"
        if not generated.is_dir() or not any(generated.iterdir()):
            self.skipTest("生成产物尚未落盘")

        for path in generated.iterdir():
            self.assertRegex(
                path.name, r"^(?:[A-Za-z_]+(?:Meta|Serialize)\.gen\.h)$",
                f"{path.name} 不是 Meta/Serialize 产物：格式绑定代码不应再生成")


if __name__ == "__main__":
    unittest.main()
