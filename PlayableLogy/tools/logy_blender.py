"""Build the Logy authoring scene, or export coat-only edits from a saved scene.

Run with Blender's --background --python options. See --help after --.
"""
import argparse
from bisect import bisect_right
import hashlib
import math
import os
from pathlib import Path
import struct
import subprocess
import sys
from tempfile import NamedTemporaryFile, mkdtemp

import bpy
from mathutils import Matrix, Quaternion, Vector

sys.path.insert(0, str(Path(__file__).resolve().parent))
from build_logy_assets import (compress_gust_gz, decompress_gust_gz, is_facial_g1a,
    pack_crae, parse_g1a_bones, read_crae, read_oid, serialize_g1a_bones, verify_g1a)
from build_logy_swords import parse_g1m_chunks

ROOT = Path(__file__).resolve().parents[3]
OVERLAYS = ROOT / "Mods/PlayableLogy/VFS/PACK00_01/Data/Win32/Character/PC09A"
AXES = Matrix.Rotation(math.pi / 2, 4, "X")
BONE_AXES = Matrix.Rotation(-math.pi / 2, 4, "Z")
BONE_AXES_INV = BONE_AXES.inverted()
COAT = range(107, 149)
FPS = 30


def read_archive(path):
    return dict(read_crae(decompress_gust_gz(path.read_bytes())))


def component(track, time):
    count, coefficients, times = track
    index = max(0, bisect_right(times, time) - 1)
    a, b, c, d = struct.unpack_from("<4f", coefficients, index * 16)
    if index + 1 == count:
        return d
    span = times[index + 1] - times[index]
    fraction = min(1.0, max(0.0, (time - times[index]) / span)) if span else 0.0
    return ((a * fraction + b) * fraction + c) * fraction + d


def local_matrix(values):
    sx, sy, sz, x, y, z, w, px, py, pz = values
    return Matrix.LocRotScale(Vector((px, py, pz)) * 0.01,
                              Quaternion((w, x, y, z)).normalized(),
                              Vector((sx, sy, sz)))


def chunk_map(blob):
    return {kind: data for kind, _, data in parse_g1m_chunks(blob)[3]}


def skeleton(archive):
    data = chunk_map(archive["PC09A_MODEL.g1m"])[b"SM1G"]
    offset, _, count, maximum = struct.unpack_from("<IIHH", data, 12)
    oid = read_oid(archive["PC09A_MODELOid.bin"])
    indices = struct.unpack_from(f"<{maximum}H", data, 28)
    assert tuple(indices) == tuple(range(count)) and count == 223
    rest, world, parents = [], [], []
    for index in range(count):
        sx, sy, sz, parent, x, y, z, w, px, py, pz, _ = struct.unpack_from(
            "<3fi8f", data, offset + index * 48)
        local = local_matrix((sx, sy, sz, x, y, z, w, px, py, pz))
        rest.append(local)
        parents.append(parent)
        world.append(world[parent] @ local if parent >= 0 else local)
    assert all("Coat_" in oid[i] for i in COAT)
    return oid[:count], rest, world, parents


def sections(data):
    output = {}
    offset = 48
    for _ in range(struct.unpack_from("<I", data, 44)[0]):
        kind, size, count = struct.unpack_from("<3I", data, offset)
        output[kind & 0xFFFF] = (count, data[offset + 12:offset + size])
        offset += size
    return output


def geometry(blob):
    chunks = chunk_map(blob)
    data = sections(chunks[b"GM1G"])
    count, matrices = struct.unpack_from("<I", chunks[b"MM1G"], 12)[0], []
    for i in range(count):
        flat = struct.unpack_from("<16f", chunks[b"MM1G"], 16 + i * 64)
        matrix = Matrix([flat[k:k+4] for k in range(0, 16, 4)]).transposed()
        matrix.translation *= 0.01
        matrices.append(matrix)
    count, raw = data[4]
    buffers = []
    offset = 0
    for _ in range(count):
        _, stride, vertices, _ = struct.unpack_from("<4I", raw, offset)
        offset += 16
        buffers.append((stride, raw[offset:offset + stride * vertices]))
        offset += stride * vertices
    count, raw = data[5]
    layouts = []
    offset = 0
    for _ in range(count):
        size = struct.unpack_from("<I", raw, offset)[0]
        ids = struct.unpack_from(f"<{size}I", raw, offset + 4)
        offset += 4 + size * 4
        size = struct.unpack_from("<I", raw, offset)[0]
        offset += 4
        attrs = {}
        for _ in range(size):
            slot, start, fmt, _, semantic = struct.unpack_from("<HHBBH", raw, offset)
            attrs[semantic] = (ids[slot], start, fmt)
            offset += 8
        layouts.append(attrs)
    count, raw = data[6]
    palettes = []
    offset = 0
    for _ in range(count):
        size = struct.unpack_from("<I", raw, offset)[0]
        offset += 4
        palette = []
        for _ in range(size):
            matrix, _, joint = struct.unpack_from("<3I", raw, offset)
            palette.append((joint & 0xFFFF, matrices[matrix]))
            offset += 12
        palettes.append(palette)
    count, raw = data[7]
    indices = []
    offset = 0
    for _ in range(count):
        size, bits, _ = struct.unpack_from("<3I", raw, offset)
        offset += 12
        index_type = {8: "B", 16: "H", 32: "I"}[bits]
        indices.append(struct.unpack_from(f"<{size}{index_type}", raw, offset))
        offset = (offset + size * (bits // 8) + 3) & ~3
    count, raw = data[8]
    for index in range(count):
        _, layout, palette, _, _, _, material, ib, _, primitive, first, size, start, num = (
            struct.unpack_from("<14I", raw, index * 56))
        attr = layouts[layout]
        palette = palettes[palette]
        faces, run = [], []
        for value in indices[ib][start:start + num]:
            vertex = value - first
            if not 0 <= vertex < size:
                run.clear()
                continue
            run.append(vertex)
            if primitive == 4 and len(run) >= 3:
                a, b, c = run[-3:]
                if len({a, b, c}) == 3:
                    faces.append((a, c, b) if len(run) % 2 == 0 else (a, b, c))
            elif primitive == 3 and len(run) == 3:
                faces.append(tuple(run))
                run.clear()
        if faces:
            yield material, attr, palette, buffers, range(first, first + size), faces


def make_rig(names, rest_world, parents, scene):
    armature = bpy.data.armatures.new("PC09A Skeleton")
    rig = bpy.data.objects.new("Logy · PC09A", armature)
    scene.collection.objects.link(rig)
    bpy.context.view_layer.objects.active = rig
    rig.select_set(True)
    rig.show_in_front = True
    armature.display_type = "STICK"
    bpy.ops.object.mode_set(mode="EDIT")
    for index, name in enumerate(names):
        bone = armature.edit_bones.new(name)
        bone.head = (0, 0, 0)
        bone.tail = (0, 0.035, 0)
        bone.matrix = AXES @ rest_world[index] @ BONE_AXES
        if parents[index] >= 0:
            bone.parent = armature.edit_bones[names[parents[index]]]
        children = [i for i, parent in enumerate(parents) if parent == index]
        if children and index in COAT:
            bone.length = max(0.015, (rest_world[children[0]].translation -
                                      rest_world[index].translation).length)
    bpy.ops.object.mode_set(mode="OBJECT")
    body = armature.collections.new("Body and face")
    coat = armature.collections.new("Coat · 42 bones")
    for index, name in enumerate(names):
        bone = armature.bones[name]
        bone["G1A bone ID"] = index
        (coat if index in COAT else body).assign(bone)
        if index in COAT:
            bone.color.palette = "THEME04" if index < 128 else "THEME03"
        rig.pose.bones[name].rotation_mode = "QUATERNION"
    body.is_visible = False
    return rig


def make_meshes(archive, rig, names, rest_world, scene):
    preview = bpy.data.collections.new("Logy · skinned preview")
    scene.collection.children.link(preview)
    assets = (
        ("Body", "default"), ("Collar front", "P_M_FurNeck_FR_xScAT"),
        ("Collar back", "P_M_FurNeck_BK_xScAT"), ("Jacket trim", "P_M_FurJacket_xScAT"),
        ("Chain front", "P_M_Chain_FR_xScAT"), ("Chain back", "P_M_Chain_BK_xScAT"),
        ("Alchemic Sword", "P_M_Wep_A_Sword1"),
    )
    colors = ((0.19, 0.25, 0.29), (0.44, 0.51, 0.55), (0.68, 0.64, 0.55),
              (0.73, 0.52, 0.39), (0.26, 0.37, 0.47), (0.26, 0.37, 0.47))
    materials = []
    for i, color in enumerate(colors):
        material = bpy.data.materials.new(f"Preview {i + 1}")
        material.diffuse_color = (*color, 1.0)
        materials.append(material)
    for label, suffix in assets:
        points, triangles, material_ids, weights = [], [], [], []
        for material, attrs, palette, buffers, vertices, faces in geometry(archive[f"PC09A_MODEL_{suffix}.g1m"]):
            start = len(points)
            for index in vertices:
                def read(semantic, format_string):
                    slot, offset, _ = attrs[semantic]
                    stride, raw = buffers[slot]
                    return struct.unpack_from(format_string, raw, index * stride + offset)
                point = Vector(read(0, "<3f")) * 0.01
                if 1 in attrs:
                    amounts = read(1, "<3f")
                    amounts = (*amounts, max(0.0, 1.0 - sum(amounts)))
                    joints = [i // 3 for i in read(2, "<4B")]
                else:
                    joints, amounts = (0,), (1.0,)
                assignment, transformed = {}, Vector((0, 0, 0))
                for joint, amount in zip(joints, amounts):
                    if amount < 1e-5:
                        continue
                    assert joint < len(palette), (label, joint, len(palette))
                    oid, inverse_bind = palette[joint]
                    transformed += (rest_world[oid] @ inverse_bind @ point) * amount
                    assignment[oid] = assignment.get(oid, 0.0) + amount
                total = sum(assignment.values())
                assert total > 0
                points.append(AXES @ (transformed / total))
                weights.append({oid: amount / total for oid, amount in assignment.items()})
            triangles.extend(tuple(start + i for i in face) for face in faces)
            material_ids.extend([material % len(materials)] * len(faces))
        mesh = bpy.data.meshes.new(label)
        mesh.from_pydata(points, [], triangles)
        assert not mesh.validate(), label
        mesh.update()
        obj = bpy.data.objects.new(label, mesh)
        preview.objects.link(obj)
        obj.parent = rig
        obj.hide_select = True
        for material in materials:
            mesh.materials.append(material)
        mesh.polygons.foreach_set("material_index", material_ids)
        mesh.polygons.foreach_set("use_smooth", [True] * len(triangles))
        groups = {}
        for index, assignment in enumerate(weights):
            for oid, amount in assignment.items():
                if oid not in groups:
                    groups[oid] = obj.vertex_groups.new(name=names[oid])
                groups[oid].add([index], amount, "REPLACE")
        modifier = obj.modifiers.new("PC09A skinning", "ARMATURE")
        modifier.object = rig
        print(f"{label}: {len(points)} vertices, {len(triangles)} faces", flush=True)
    return preview


def time_samples(duration):
    count = max(1, round(duration * FPS))
    return [min(i / FPS, duration) for i in range(count)] + [duration]


def basis_values(track_data, times, rest_inverse):
    # Sample the G1A spline in the same native local space used by the exporter.
    output, previous = [], None
    for time in times:
        values = tuple(component(track, time) for track in track_data)
        basis = BONE_AXES_INV @ rest_inverse @ local_matrix(values) @ BONE_AXES
        pos, rotation, size = basis.decompose()
        if previous is not None and previous.dot(rotation) < 0:
            rotation.negate()
        previous = rotation
        output.append((*pos, *rotation, *size))
    return output


def actions_from_archives(rig, names, rest):
    clips = []
    rest_inverse = [matrix.inverted() for matrix in rest]
    for archive in sorted(OVERLAYS.glob("*.elixir.gz")):
        if archive.name.endswith("MODEL.elixir.gz"):
            continue
        digest = hashlib.sha256(archive.read_bytes()).hexdigest()
        for entry, blob in read_archive(archive).items():
            if not entry.endswith(".g1a") or is_facial_g1a(entry):
                continue
            name = entry.removeprefix("PC09A_").removesuffix(".g1a")
            if not name.startswith("B_") and name != "F_RUN":
                continue
            _, duration, bones = parse_g1a_bones(blob)
            times = time_samples(duration)
            action = bpy.data.actions.new(name)
            action.use_fake_user = True
            action.use_frame_range = True
            action.frame_start, action.frame_end = 1, len(times)
            action["Archive"] = archive.name
            action["Clip"] = entry
            action["SHA256"] = digest
            action.asset_mark()
            slot = action.slots.new(id_type="OBJECT", name=rig.name)
            channelbag = action.layers.new("PC09A").strips.new(type="KEYFRAME").channelbag(slot, ensure=True)
            for index, (_, tracks) in bones.items():
                samples = basis_values(tracks, times, rest_inverse[index])
                pose = rig.pose.bones[names[index]]
                group = "Coat" if index in COAT else names[index]
                for path, offset, dimensions in (("location", 0, 3), ("rotation_quaternion", 3, 4), ("scale", 7, 3)):
                    for axis in range(dimensions):
                        values = [row[offset + axis] for row in samples]
                        static = max(values) - min(values) < 1e-6
                        curve = channelbag.fcurves.new(pose.path_from_id(path), index=axis, group_name=group)
                        count = 2 if static else len(times)
                        curve.keyframe_points.add(count)
                        items = ((1, values[0]), (len(times), values[-1])) if static else enumerate(values, 1)
                        curve.keyframe_points.foreach_set("co", [v for pair in items for v in pair])
                        for key in curve.keyframe_points:
                            key.interpolation = "LINEAR"
                        curve.update()
            clips.append((action, slot))
            print(f"{name}: {len(times)} sampled frames", flush=True)
    assert len(clips) == 31, len(clips)
    return clips


def build(path):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.name = "Coat Authoring"
    scene.render.fps = FPS
    names, rest, rest_world, parents = skeleton(read_archive(OVERLAYS / "PC09A_MODEL.elixir.gz"))
    rig = make_rig(names, rest_world, parents, scene)
    preview = make_meshes(read_archive(OVERLAYS / "PC09A_MODEL.elixir.gz"), rig, names, rest_world, scene)
    clips = actions_from_archives(rig, names, rest)
    def priority(pair):
        name = pair[0].name
        return ({"B_WAIT": 0, "B_RUN": 1, "B_ATTACK_01": 2}.get(name, 3), name)
    clips.sort(key=priority)
    animation = rig.animation_data_create()
    animation.action, animation.action_slot = clips[0]
    scene.frame_end = int(clips[0][0].frame_end)
    sheet = bpy.data.scenes.new("Action Sheet")
    sheet.render.fps = FPS
    sheet_rig = rig.copy()
    sheet_rig.name = "Logy · action sheet"
    sheet.collection.objects.link(sheet_rig)
    sheet_rig.animation_data_clear()
    track = sheet_rig.animation_data_create().nla_tracks.new()
    track.name = "All 31 actions"
    for obj in preview.objects:
        instance = obj.copy()
        sheet.collection.objects.link(instance)
        instance.parent = sheet_rig
        instance.modifiers[0].object = sheet_rig
    frame = 1
    for action, slot in clips:
        sheet.timeline_markers.new(action.name, frame=frame)
        strip = track.strips.new(action.name, frame, action)
        strip.action_slot = slot
        frame = int(strip.frame_end) + 12
    sheet.frame_end = frame - 12
    sheet.view_layers[0].objects.active = sheet_rig
    sheet_rig.select_set(True, view_layer=sheet.view_layers[0])
    readme = bpy.data.texts.new("READ ME · Coat Authoring")
    readme.write(
        "COAT AUTHORING\n\n"
        "Select Logy and switch to Pose Mode. The 42 coat bones are visible by default.\n"
        "Use the Action Editor to pick an action. B_WAIT, B_RUN and B_ATTACK_01 are good starting points.\n"
        "The Action Sheet scene plays all 31 actions in order. Its strips refer to the editable Actions.\n"
        "Each Action contains sampled body motion for reference. Keyframe coat location, rotation\n"
        "or scale. Retain the action name, slot and original 30 fps duration. Match the end and\n"
        "start poses for looping motions.\n\n"
        "The mesh is a skinned preview with flat materials. Facial shape animation is not previewed.\n"
        "Use Mods/PlayableLogy/tools/logy_blender.py export to produce staged game archives.\n"
        "Export reads saved pose keyframes on the coat bones and keeps every other original\n"
        "game track intact. For edited actions, the exporter samples the evaluated coat pose\n"
        "when coat constraints are enabled. Pass --action for an IK-only edit.\n"
    )
    for screen in bpy.data.screens:
        for area in screen.areas:
            if area.type == "VIEW_3D":
                space = area.spaces.active
                space.shading.color_type = "MATERIAL"
                space.overlay.show_floor = False
                space.region_3d.view_distance = 3.4
                space.region_3d.view_location = (0, 0, 0.85)
                space.region_3d.view_rotation = Quaternion((0.865, 0.464, 0.087, 0.163)).normalized()
            if area.type == "DOPESHEET_EDITOR" and area.ui_type == "TIMELINE":
                area.ui_type = "DOPESHEET"
                area.spaces.active.mode = "ACTION"
    scene.frame_set(1)
    bpy.context.view_layer.objects.active = rig
    bpy.ops.object.mode_set(mode="POSE")
    bpy.ops.wm.save_as_mainfile(filepath=str(path), compress=True)


def native_samples(values, rest):
    output, previous = [], None
    for v in values:
        basis = Matrix.LocRotScale(Vector(v[:3]), Quaternion(v[3:7]).normalized(), Vector(v[7:10]))
        pos, q, size = (rest @ BONE_AXES @ basis @ BONE_AXES_INV).decompose()
        if previous is not None and previous.dot(q) < 0:
            q.negate()
        previous = q
        output.append((*size, q.x, q.y, q.z, q.w, *(pos * 100)))
    return output


def linear_track(values, times):
    data = b"".join(struct.pack("<4f", 0, 0, b - a, a) for a, b in zip(values, values[1:]))
    return len(times), data + struct.pack("<4f", 0, 0, 0, values[-1]), tuple(times)


def pose_changed(values, baseline):
    for row, reference in zip(values, baseline):
        if any(abs(a - b) > 2e-5 for a, b in zip(row[:3] + row[7:], reference[:3] + reference[7:])):
            return True
        rotation = Quaternion(row[3:7]).normalized()
        expected = Quaternion(reference[3:7]).normalized()
        sign = -1 if rotation.dot(expected) < 0 else 1
        if any(abs(a * sign - b) > 2e-5 for a, b in zip(rotation, expected)):
            return True
    return False


def evaluated_coat_samples(rig, action, names, frame_count):
    scene = bpy.data.scenes["Coat Authoring"]
    bpy.context.window.scene = scene
    rig.animation_data.action = action
    rig.animation_data.action_slot = action.slots[0]
    rig.animation_data.use_nla = False
    samples = {index: [] for index in COAT}
    for frame in range(1, frame_count + 1):
        scene.frame_set(frame)
        evaluated = rig.evaluated_get(bpy.context.evaluated_depsgraph_get())
        for index, result in samples.items():
            pose = evaluated.pose.bones[names[index]]
            parent = pose.parent
            basis = pose.bone.convert_local_to_pose(
                pose.matrix, pose.bone.matrix_local,
                parent_matrix=parent.matrix, parent_matrix_local=parent.bone.matrix_local,
                invert=True,
            )
            position, rotation, size = basis.decompose()
            if result and rotation.dot(Quaternion(result[-1][3:7])) < 0:
                rotation.negate()
            result.append((*position, *rotation, *size))
    return samples


def original_archive(filename, checksum, source):
    for path in dict.fromkeys((source / filename, OVERLAYS / filename)):
        if path.is_file():
            data = path.read_bytes()
            if hashlib.sha256(data).hexdigest() == checksum:
                return data

    repo = ROOT / "Mods"
    relative = (OVERLAYS / filename).relative_to(repo).as_posix()
    revisions = subprocess.run(
        ["git", "-C", str(repo), "log", "--all", "--format=%H", "--", relative],
        capture_output=True, text=True, check=False,
    )
    for revision in revisions.stdout.splitlines():
        match = subprocess.run(
            ["git", "-C", str(repo), "show", f"{revision}:{relative}"],
            capture_output=True, check=False,
        )
        if match.returncode == 0 and hashlib.sha256(match.stdout).hexdigest() == checksum:
            return match.stdout
    raise ValueError(f"Original {filename} does not match this project. Pass --source with its original archives.")


def apply_tracks(installed, baseline, edits):
    entries = dict(read_crae(decompress_gust_gz(installed)))
    for clip, replacements in edits.items():
        native_header, duration, bones = parse_g1a_bones(entries[clip])
        _, base_duration, original = parse_g1a_bones(baseline[clip])
        if duration != base_duration or bones.keys() != original.keys() or any(
            bones[i] != original[i] for i in bones if i not in COAT
        ):
            raise ValueError(f"Installed body or timing data differs for {clip}")
        if all(bones[index] == track for index, track in replacements.items()):
            continue
        bones.update(replacements)
        result = serialize_g1a_bones(native_header, len(bones), bones)
        verify_g1a(result, len(bones))
        entries[clip] = result
    return entries


def write_atomic(path, data):
    with NamedTemporaryFile(dir=path.parent, delete=False) as stream:
        staged = Path(stream.name)
        stream.write(data)
    try:
        os.chmod(staged, path.stat().st_mode & 0o777)
        os.replace(staged, path)
    finally:
        staged.unlink(missing_ok=True)


def install_archives(payloads, dry_run):
    if not payloads:
        print("The installed archives already contain these edits.", flush=True)
        return
    if dry_run:
        for path in payloads:
            print(f"Would install {path.name}", flush=True)
        return
    backup = Path(mkdtemp(prefix="logy-coat-import-"))
    for path, (original, _) in payloads.items():
        (backup / path.name).write_bytes(original)
    replaced = []
    try:
        for path, (original, updated) in payloads.items():
            if path.read_bytes() != original:
                raise ValueError(f"{path.name} changed during import")
            write_atomic(path, updated)
            replaced.append(path)
    except BaseException:
        for path in reversed(replaced):
            write_atomic(path, payloads[path][0])
        raise
    print(f"Installed {len(replaced)} archives. Backup: {backup}", flush=True)


def export(output, action_names, source, dry_run=False):
    rig = bpy.data.objects["Logy · PC09A"]
    names, rest, _, _ = skeleton(read_archive(OVERLAYS / "PC09A_MODEL.elixir.gz"))
    rest_inverse = [matrix.inverted() for matrix in rest]
    baselines_by_archive = {}
    updates = {}
    actions = [action for action in bpy.data.actions if "Clip" in action and
               (not action_names or action.name in action_names)]
    if action_names and set(action_names) != {action.name for action in actions}:
        raise ValueError("One or more named actions were not found")
    for action in actions:
        filename = action["Archive"]
        if Path(filename).name != filename or not filename.startswith("PC09A_") or not filename.endswith(".elixir.gz"):
            raise ValueError(f"Invalid archive name in Action {action.name}")
        if filename not in baselines_by_archive:
            raw = original_archive(filename, action["SHA256"], source)
            baselines_by_archive[filename] = dict(read_crae(decompress_gust_gz(raw)))
        entry = action["Clip"]
        _, duration, bones = parse_g1a_bones(baselines_by_archive[filename][entry])
        times = time_samples(duration)
        curves = action.layers[0].strips[0].channelbag(action.slots[0]).fcurves
        curves = {(curve.data_path, curve.array_index): curve for curve in curves}
        changes = {}
        baselines = {}
        for index in COAT:
            _, tracks = bones[index]
            baseline = basis_values(tracks, times, rest_inverse[index])
            pose = rig.pose.bones[names[index]]
            keys = [
                curves.get((pose.path_from_id(path), axis))
                for path, dimensions in (("location", 3), ("rotation_quaternion", 4), ("scale", 3))
                for axis in range(dimensions)
            ]
            values = [
                tuple(curve.evaluate(frame) if curve else baseline[frame - 1][i]
                      for i, curve in enumerate(keys))
                for frame in range(1, len(times) + 1)
            ]
            baselines[index] = baseline
            if pose_changed(values, baseline):
                changes[index] = values
        has_constraints = any(c.enabled and not c.mute for index in COAT
                              for c in rig.pose.bones[names[index]].constraints)
        if has_constraints and (changes or action_names):
            evaluated = evaluated_coat_samples(rig, action, names, len(times))
            changes = {index: values for index, values in evaluated.items()
                       if pose_changed(values, baselines[index])}
        if not changes:
            continue
        replacements = {}
        for index, values in changes.items():
            converted = native_samples(values, rest[index])
            replacements[index] = (bones[index][0], [
                linear_track([row[i] for row in converted], times) for i in range(10)
            ])
        updates.setdefault(filename, {})[entry] = replacements
        method = "evaluated pose" if has_constraints else "pose keyframes"
        print(f"{action.name}: {len(changes)} edited coat bones from {method}", flush=True)

    payloads = {}
    for filename, edits in updates.items():
        path = OVERLAYS / filename
        installed = path.read_bytes()
        entries = apply_tracks(installed, baselines_by_archive[filename], edits)
        updated = compress_gust_gz(pack_crae(entries.items()))
        if entries != dict(read_crae(decompress_gust_gz(installed))):
            payloads[path] = installed, updated
    if output is None:
        install_archives(payloads, dry_run)
        return
    for path, (_, data) in payloads.items():
        output.mkdir(parents=True, exist_ok=True)
        staged = output / path.name
        staged.write_bytes(data)
        print(staged, flush=True)
    print(f"{len(payloads)} changed archives written. Installed game files were not edited.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="operation", required=True)
    commands.add_parser("build").add_argument("output", type=Path)
    writer = commands.add_parser("export")
    writer.add_argument("output", type=Path)
    importer = commands.add_parser("import")
    importer.add_argument("--dry-run", action="store_true")
    for command in (writer, importer):
        command.add_argument("--action", action="append", default=[])
        command.add_argument("--source", type=Path, default=OVERLAYS,
                             help="Directory containing the original animation archives")
    args = parser.parse_args(sys.argv[sys.argv.index("--") + 1:])
    if args.operation == "build":
        build(args.output.resolve())
    else:
        output = args.output.resolve() if args.operation == "export" else None
        export(output, args.action, args.source.resolve(), getattr(args, "dry_run", False))


if __name__ == "__main__":
    main()
