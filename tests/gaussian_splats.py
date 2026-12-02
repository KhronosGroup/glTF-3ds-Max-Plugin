r"""Exercise the normal Khronos importer in a disposable 3ds Max 2027.3+ session.

In the Python console of a fresh, empty Max:
    import runpy
    test = runpy.run_path(r"C:\checkout\tests\gaussian_splats.py")
    print(test["run"](r"C:\checkout\Packages\3ds Max 2027\Plugins\KHRglTFImporter_2027.dli",
                      r"C:\temp"))

The test imports and reopens its own scene. It returns its temporary directory
and the native readbacks. To generate just the glTF files, run this script with
an output directory using ordinary Python 3.
"""
import base64
import copy
import hashlib
import json
import math
from pathlib import Path
import struct
import tempfile


EXT = 'KHR_gaussian_splatting'


def write_fixtures(folder):
    folder = Path(folder)
    folder.mkdir(parents=True, exist_ok=True)
    raw = bytearray()
    views = []
    accessors = []

    def view(data, stride=None):
        raw.extend(bytes(-len(raw) % 4))
        entry = dict(buffer=0, byteOffset=len(raw), byteLength=len(data))
        if stride is not None:
            entry['byteStride'] = stride
        views.append(entry)
        raw.extend(data)
        return len(views) - 1

    def attribute(data, shape, component, **extra):
        index = view(data, extra.pop('stride', None))
        accessors.append(dict(bufferView=index, count=3, type=shape, componentType=component, **extra))
        return len(accessors) - 1

    position = attribute(struct.pack('<12f', 0, 0, 0, 9, 1, 0, 0, 9, 0, 1, 0, 9),
                         'VEC3', 5126, stride=16, min=[0, 0, 0], max=[1, 1, 0])
    attrs = {'POSITION': position}
    attrs[EXT + ':ROTATION'] = attribute(bytes([0, 0, 0, 127]) * 3, 'VEC4', 5120, normalized=True)
    attrs[EXT + ':SCALE'] = attribute(struct.pack('<4H', 512, 1024, 2048, 0) * 3,
                                      'VEC3', 5123, stride=8, normalized=True)
    indices_view = view(bytes([0, 1, 2]))
    attrs[EXT + ':OPACITY'] = len(accessors)
    accessors.append(dict(type='SCALAR', componentType=5121, normalized=True, count=3,
                          sparse=dict(count=3, indices=dict(bufferView=indices_view, componentType=5121),
                                      values=dict(bufferView=view(bytes([51, 127, 204]))))))
    for degree in range(4):
        for coefficient in range(2 * degree + 1):
            band = degree * degree + coefficient
            values = [band * .01 + point * .1 + color * .001 for point in range(3) for color in range(3)]
            semantic = f'{EXT}:SH_DEGREE_{degree}_COEF_{coefficient}'
            attrs[semantic] = attribute(struct.pack('<9f', *values), 'VEC3', 5126)
    order = attribute(bytes([2, 0, 2]), 'SCALAR', 5121)
    splat = dict(mode=0, indices=order, attributes=attrs, extensions={
        EXT: dict(kernel='ellipse', colorSpace='srgb_rec709_display')})
    doc = dict(asset=dict(version='2.0'), scene=0, scenes=[dict(nodes=[0])],
               nodes=[dict(name='Synthetic splat', mesh=0)], meshes=[dict(primitives=[splat])],
               extensionsUsed=[EXT], extensionsRequired=[EXT], buffers=[dict(byteLength=len(raw))],
               bufferViews=views, accessors=accessors)

    def chunk(data, kind, pad):
        data += pad * (-len(data) % 4)
        return struct.pack('<I4s', len(data), kind) + data

    chunks = chunk(json.dumps(doc).encode(), b'JSON', b' ') + chunk(bytes(raw), b'BIN\0', b'\0')
    (folder/'splat.glb').write_bytes(struct.pack('<4sII', b'glTF', 2, 12 + len(chunks)) + chunks)
    doc['buffers'][0]['uri'] = 'splat.bin'
    (folder/'splat.bin').write_bytes(raw)
    (folder/'external.gltf').write_text(json.dumps(doc), encoding='utf-8')
    mixed = copy.deepcopy(doc)
    mixed['meshes'][0]['primitives'].append(dict(mode=4, attributes={'POSITION': position}))
    mixed['nodes'].append(dict(name='Translated instance', mesh=0, translation=[4, 5, 6]))
    mixed['scenes'][0]['nodes'].append(1)

    def embed(name, data):
        mixed['buffers'][0]['uri'] = 'data:application/octet-stream;base64,' + base64.b64encode(data).decode()
        (folder/name).write_text(json.dumps(mixed), encoding='utf-8')

    embed('mixed.gltf', raw)
    raw[views[indices_view]['byteOffset'] + 2] = 3  # outside the three-row sparse accessor
    embed('invalid.gltf', raw)


def run(dli, work):
    from pymxs import runtime as rt

    if list(rt.objects) or str(rt.maxFileName) or rt.getSaveRequired():
        raise RuntimeError('Run this test in a new empty 3ds Max session.')
    dli = Path(dli).resolve(strict=True)
    folder = Path(tempfile.mkdtemp(prefix='gaussian-splats-', dir=work))
    write_fixtures(folder)
    rt.loadDllsFromDir(str(dli.parent), dli.name)
    importer = rt.execute('(local reader = undefined; for c in importerPlugin.classes '
                          'where c.classID[1] == 0x87a91a65L and c.classID[2] == 0xa2560866L '
                          'do (reader = c; exit); reader)')
    if importer is None:
        raise RuntimeError('The normal Khronos glTF importer is unavailable.')
    name = Path(str(importer.dllName)).name
    manager = rt.pluginManager
    loaded = {Path(str(manager.pluginDllFullPath(i))).resolve()
              for i in range(1, manager.pluginDllCount + 1)
              if str(manager.pluginDllName(i)).casefold() == name.casefold()}
    if loaded != {dli}:
        raise RuntimeError(f'Unexpected DLL for {importer}: {loaded}')

    def read_points(splat):
        probe = rt.copy(splat)
        try:
            rt.convertTo(probe, rt.Editable_Point)
            return list(rt.execute(f'''(
                local iface = (maxOps.getNodeByHandle {probe.handle}).PointObject
                local chan = 0, v = undefined, data = #(iface.GetPointCount())
                for name in #("Autodesk 3dsmax GS-Opacity", "Autodesk 3dsmax GS-f_rest_0",
                              "Autodesk 3dsmax GS-f_rest_44") do (
                    if not (iface.GetChannelId name &chan) do throw ("Missing channel " + name)
                    for id = 0 to 2 do (
                        if not (iface.GetChannelValue chan id &v) do throw "Missing point"
                        append data v
                    )
                )
                data
            )'''))
        finally:
            rt.delete(probe)

    def check_splat(node):
        data = read_points(node)
        # Point indices [2,0,2], channel-major layout in the native Gaussian.
        expected = [3, .8, .2, .8, .21, .01, .21, .352, .152, .352]
        if len(data) != len(expected) or not all(math.isclose(x, y, abs_tol=.0005)
                                                 for x, y in zip(data, expected)):
            raise AssertionError(f'Unexpected native count, opacity or SH: {data}')
        source = Path(str(node.sourceFile)).resolve(strict=True)
        digest = hashlib.sha256(source.read_bytes()).hexdigest()
        if source.stem != digest:
            raise AssertionError(f'Incorrect asset hash: {source}')
        return source

    report = dict(dll=str(dli), importer=str(importer), version=str(rt.maxVersion()), cases={})
    files = set()
    images = folder/'images'
    images.mkdir()
    image_dir = rt.Name('image')
    previous_images = rt.getDir(image_dir)
    try:
        rt.setDir(image_dir, str(images))
        for name, count in [('splat.glb', 1), ('external.gltf', 1), ('mixed.gltf', 2), ('invalid.gltf', 0)]:
            before = {n.handle for n in rt.objects}
            ok = bool(rt.importFile(str(folder/name), rt.Name('noPrompt'), using=importer))
            new = [n for n in rt.objects if n.handle not in before]
            splats = [n for n in new if rt.classOf(n) == rt.GaussianSplat]
            if ok != bool(count) or len(splats) != count or (not ok and new):
                raise AssertionError(f'{name}: imported={ok}, nodes={len(new)}, splats={len(splats)}')
            if name == 'mixed.gltf':
                parents = [n.parent for n in splats]
                if (None in parents or any(rt.classOf(p) != rt.Editable_mesh for p in parents)
                        or rt.distance(parents[0].pos, parents[1].pos) == 0):
                    raise AssertionError('Mixed splats must follow separate transformed mesh parents.')
            for node in splats:
                files.add(check_splat(node))
            report['cases'][name] = dict(imported=ok, nodes=len(new), splats=len(splats))
        if len(files) != 1:
            raise AssertionError('Equivalent GLB, BIN and data URI inputs did not reuse the same PLY.')
        scene = str(folder/'roundtrip.max')
        if not rt.saveMaxFile(scene, quiet=True) or not rt.loadMaxFile(scene, quiet=True):
            raise AssertionError('Could not save and reopen the test scene.')
        restored = [n for n in rt.objects if rt.classOf(n) == rt.GaussianSplat]
        if len(restored) != 4 or {check_splat(n) for n in restored} != files:
            raise AssertionError('Gaussian splats did not survive scene reopen.')
        report.update(restored=len(restored), ply=str(next(iter(files))))
        (folder/'result.json').write_text(json.dumps(report, indent=2), encoding='utf-8')
        return folder, report
    finally:
        rt.setDir(image_dir, previous_images)


if __name__ == '__main__':
    import argparse
    parser = argparse.ArgumentParser(description='Generate synthetic Gaussian splat import fixtures.')
    parser.add_argument('folder', type=Path)
    write_fixtures(parser.parse_args().folder)
