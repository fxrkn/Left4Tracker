# Left4Tracker logo: an ammo can and a magnifier with a stencil 4 behind its clear glass.
# Inspired by L4D2's ammo packs, but modeled and painted from scratch: no game files are used.
#   blender -b --factory-startup -P left4tracker_logo.py -- <out folder> [size] [samples] [small]
# "small": the simpler version for 16 and 24 px (bigger lens, no small parts).
# Writes left4tracker-logo[-small].blend and .png (transparent background).
# Then: tools\make-icon.ps1 <left4tracker-logo.png> <left4tracker-logo-small.png> makes assets\icon.ico and assets\logo.png.
import bpy, math, os, sys
from mathutils import Vector

args = sys.argv[sys.argv.index("--") + 1:]
out = os.path.abspath(args[0])
size = int(args[1]) if len(args) > 1 else 1024
samples = int(args[2]) if len(args) > 2 else 96
tiny = "small" in args
name_out = "left4tracker-logo-small" if tiny else "left4tracker-logo"

bpy.ops.wm.read_factory_settings(use_empty=True)
scene = bpy.context.scene


def material(name, color, metallic=0.0, rough=0.5, wear=0.0, below=None, split=0.0, grime=0.45):
    """Painted metal. wear: how much bare steel shows on the edges. below: a second paint under height split."""
    m = bpy.data.materials.new(name)
    m.use_nodes = True
    nt, L = m.node_tree, m.node_tree.links
    p = next(n for n in nt.nodes if n.type == 'BSDF_PRINCIPLED')
    p.inputs['Metallic'].default_value = metallic
    p.inputs['Roughness'].default_value = rough
    coord = nt.nodes.new('ShaderNodeTexCoord')

    def math_node(op, a, b=None, clamp=False):
        n = nt.nodes.new('ShaderNodeMath')
        n.operation, n.use_clamp = op, clamp
        for i, v in enumerate((a, b)):
            if v is None:
                continue
            if isinstance(v, (int, float)):
                n.inputs[i].default_value = v
            else:
                L.new(v, n.inputs[i])
        return n.outputs[0]

    def mix(f, a, b):
        n = nt.nodes.new('ShaderNodeMix')
        n.data_type = 'RGBA'
        L.new(f, n.inputs[0])
        for i, v in ((6, a), (7, b)):
            if isinstance(v, tuple):
                n.inputs[i].default_value = (*v, 1)
            else:
                L.new(v, n.inputs[i])
        return n.outputs[2]

    def noise(scale, detail):
        n = nt.nodes.new('ShaderNodeTexNoise')
        n.inputs['Scale'].default_value, n.inputs['Detail'].default_value = scale, detail
        L.new(coord.outputs['Object'], n.inputs['Vector'])
        return n.outputs[0]

    col = color
    if below:
        sep = nt.nodes.new('ShaderNodeSeparateXYZ')
        L.new(coord.outputs['Object'], sep.inputs[0])
        col = mix(math_node('LESS_THAN', sep.outputs[2], split), color, below)
    dirt = math_node('MULTIPLY', math_node('SUBTRACT', noise(2.0, 6), 0.42), 4.0, True)
    dark = math_node('MULTIPLY', math_node('SUBTRACT', 1.0, dirt), grime)
    col = mix(dark, col, (0.03, 0.022, 0.015))
    if wear:   # edges: where the rounded normal differs from the real one, broken up by noise
        bev = nt.nodes.new('ShaderNodeBevel')
        bev.samples = 8
        bev.inputs['Radius'].default_value = 0.06
        geo = nt.nodes.new('ShaderNodeNewGeometry')
        dot = nt.nodes.new('ShaderNodeVectorMath')
        dot.operation = 'DOT_PRODUCT'
        L.new(bev.outputs[0], dot.inputs[0])
        L.new(geo.outputs['True Normal'], dot.inputs[1])
        edge = math_node('MULTIPLY', math_node('SUBTRACT', 0.985, dot.outputs['Value']), 30.0, True)
        chips = math_node('MULTIPLY', math_node('SUBTRACT', noise(4.5, 8), 0.62 - 0.2 * wear), 40.0, True)   # crisp chips, not a haze
        mask = math_node('MULTIPLY', edge, chips, True)
        col = mix(mask, col, (0.42, 0.40, 0.37))
    if isinstance(col, tuple):
        p.inputs['Base Color'].default_value = (*col, 1)
    else:
        L.new(col, p.inputs['Base Color'])
    return m


def finish(o, mat, bevel):
    o.data.materials.clear()
    o.data.materials.append(mat)
    if bevel:
        b = o.modifiers.new("Bevel", 'BEVEL')
        b.width, b.segments = bevel, 3
        b.limit_method, b.angle_limit = 'ANGLE', math.radians(35)
        b.use_clamp_overlap = True
    bpy.ops.object.select_all(action='DESELECT')
    o.select_set(True)
    bpy.context.view_layer.objects.active = o
    bpy.ops.object.shade_smooth_by_angle(angle=math.radians(35))
    return o


def apply(o):
    bpy.ops.object.select_all(action='DESELECT')
    o.select_set(True)
    bpy.context.view_layer.objects.active = o
    bpy.ops.object.transform_apply(location=True, rotation=True, scale=True)


def box(x, y, z, w, d, h, mat=None, bevel=0.03):
    bpy.ops.mesh.primitive_cube_add(size=1, location=(x, y, z))
    o = bpy.context.object
    o.scale = (w, d, h)
    apply(o)
    return finish(o, mat, bevel) if mat else o


def cyl(x, y, z, r, depth, axis='Z', mat=None, bevel=0.0, sides=64, r2=None):
    bpy.ops.mesh.primitive_cone_add(vertices=sides, radius1=r, radius2=r if r2 is None else r2, depth=depth)
    o = bpy.context.object
    o.rotation_euler = {'Z': (0, 0, 0), 'Y': (math.pi / 2, 0, 0), 'X': (0, math.pi / 2, 0)}[axis]
    o.location = (x, y, z)
    apply(o)
    return finish(o, mat, bevel) if mat else o


def tube(points, r, mat, radii=None, closed=False):
    c = bpy.data.curves.new("tube", 'CURVE')
    c.dimensions, c.bevel_depth, c.bevel_resolution, c.use_fill_caps = '3D', r, 6, True
    s = c.splines.new('NURBS')
    s.points.add(len(points) - 1)
    for i, p in enumerate(points):
        s.points[i].co = (*p, 1)
        s.points[i].radius = radii[i] if radii else 1
    s.use_endpoint_u, s.order_u, s.use_cyclic_u, s.resolution_u = not closed, 3, closed, 12
    o = bpy.data.objects.new("tube", c)
    scene.collection.objects.link(o)
    c.materials.append(mat)
    return o


def group(name, parts, loc, turn=(0, 0, 0), scale=1.0):
    e = bpy.data.objects.new(name, None)
    scene.collection.objects.link(e)
    for o in parts:
        o.parent = e
    e.location, e.rotation_euler, e.scale = loc, [math.radians(a) for a in turn], scale if isinstance(scale, tuple) else (scale,) * 3


def plain(name, color, rough=0.2, alpha=1.0, glow=0.0):
    m = bpy.data.materials.new(name)
    m.use_nodes = True
    p = next(n for n in m.node_tree.nodes if n.type == 'BSDF_PRINCIPLED')
    p.inputs['Base Color'].default_value, p.inputs['Roughness'].default_value = (*color, 1), rough
    p.inputs['Alpha'].default_value = alpha
    if glow:
        p.inputs['Emission Color'].default_value, p.inputs['Emission Strength'].default_value = (*color, 1), glow
    return m


def plate(points, y, thick, mat, bevel=0.0):
    """A flat (x, z) polygon on the front."""
    n = len(points)
    v = [(x, yy, z) for yy in (y - thick, y) for x, z in points]
    f = [tuple(range(n)), tuple(reversed(range(n, 2 * n)))] + [(i, i + n, (i + 1) % n + n, (i + 1) % n) for i in range(n)]
    me = bpy.data.meshes.new("plate")
    me.from_pydata(v, [], f)
    o = bpy.data.objects.new("plate", me)
    scene.collection.objects.link(o)
    bpy.context.view_layer.objects.active = o
    bpy.ops.object.select_all(action='DESELECT')
    o.select_set(True)
    bpy.ops.object.mode_set(mode='EDIT')
    bpy.ops.mesh.select_all(action='SELECT')
    bpy.ops.mesh.normals_make_consistent(inside=False)
    bpy.ops.object.mode_set(mode='OBJECT')
    return finish(o, mat, bevel)


def digit(cx, cz, s, y, turn=0.0):
    """Plain stencil 4. turn: degrees, to stand upright inside the leaning magnifier."""
    t = math.radians(turn)
    out = []
    for pts in ([(-.42, -.12), (-.42, -.28), (.03, -.28), (.03, -.12)], [(-.42, -.05), (-.21, -.05), (.05, .50), (-.15, .50)],
                [(.09, -.50), (.28, -.50), (.28, -.28), (.42, -.28), (.42, -.12), (.28, -.12), (.28, .50), (.13, .50), (.09, .42)]):
        q = [(cx + x * s, cz + z * s) for x, z in pts]
        out.append(plate([(x * math.cos(t) + z * math.sin(t), -x * math.sin(t) + z * math.cos(t)) for x, z in q], y, 0.008, INK))
        out[-1].visible_shadow = False      # no second 4 on the box behind the glass
    return out


ORANGE, OLIVE = (0.90, 0.33, 0.025), (0.115, 0.135, 0.055)
w, d, h, split = 2.6, 1.15, 1.85, -0.36     # the can, centred on the origin; olive under height split
front, top = -d / 2, h / 2                  # the front faces -Y
wear, grime = (0, 0.0) if tiny else (0.62, 0.14)
CAN = material("Can", ORANGE, 0, 0.42, wear, OLIVE, split, grime)
LID = material("Lid", ORANGE, 0, 0.42, wear, grime=grime)
STEEL = material("Steel", (0.80, 0.81, 0.82), 0.35, 0.33, grime=0.10)
BLACK = plain("Black", (0.02, 0.02, 0.024), 0.5)
INK = plain("Stencil ink", (0.012, 0.010, 0.010), 0.7)
WIRE = plain("Wire", (0.10, 0.10, 0.105), 0.4)
WHITE = plain("Highlight", (0.85, 0.85, 0.82), 0.5)
GLASS = plain("Clear lens", (0.62, 0.88, 1.0), 0.05, 0.05)

# --- Can, lid with a slanted front flap ---
box(0, 0, 0, w, d, h, CAN, 0.07)
box(0, 0, top + 0.02, w + 0.12, d + 0.12, 0.17, LID, 0.045)
plate([(-w / 2 - 0.02, top), (w / 2 + 0.02, top), (w / 2 + 0.02, top - 0.22), (-w / 2 + 0.55, top - 0.62), (-w / 2 - 0.02, top - 0.62)],
      front, 0.055, LID, 0.02)

# --- Strap handle on top, wire loops, latch on the end ---
r = 0.115 if tiny else 0.085
strap = tube([(-.62, 0, top + .10), (-.60, 0, top + .34), (-.42, 0, top + .43), (.42, 0, top + .43), (.60, 0, top + .34), (.62, 0, top + .10)], r, BLACK)
strap.scale = (1, 1.7, 1)
if not tiny:
    for x in (-.62, .62):
        box(x, 0, top + 0.12, 0.30, 0.46, 0.07, LID, 0.025)
        tube([(x - .09, -.20, top + .15), (x + .09, -.20, top + .15), (x + .09, .20, top + .15), (x - .09, .20, top + .15)], 0.03, WIRE, closed=True)
    X = w / 2
    box(X + 0.04, 0, 0.46, 0.08, 0.50, 0.62, LID, 0.03)
    box(X + 0.10, 0, 0.50, 0.06, 0.28, 0.34, WIRE, 0.02)
    tube([(X + .04, -.27, .10), (X + .12, -.27, .06), (X + .12, -.27, -.24), (X + .12, .27, -.24), (X + .12, .27, .06), (X + .04, .27, .10)], 0.035, WIRE)

# --- Magnifier: lens centre at the origin, then leaned. It stays inside the can's outline ---
R0 = 0.43
thick, grip = (0.08, 0.43) if tiny else (0.055, 0.66)
lean, spot, scale = 50, (-0.22, front - 0.22, 0.20) if tiny else (-0.30, front - 0.18, 0.27), 1.40 if tiny else 1.28
bpy.ops.mesh.primitive_torus_add(major_radius=R0, minor_radius=thick, major_segments=96, minor_segments=20, rotation=(math.pi / 2, 0, 0))
glass = cyl(0, 0, 0, R0, 0.04, 'Y', GLASS)
glass.visible_shadow = False                # clear glass doesn't darken what's behind it
parts = [finish(bpy.data.objects["Torus"], STEEL, 0), glass, cyl(0, 0, -R0 - 0.12, 0.07, 0.14, 'Z', STEEL),
         cyl(0, 0, -R0 - 0.17 - grip / 2, 0.105, grip, 'Z', BLACK, 0.035, r2=0.09),
         tube([(math.cos(math.radians(a)) * 0.33, -0.035, math.sin(math.radians(a)) * 0.33) for a in range(135, 191, 8)], 0.022, WHITE)]
parts += digit(0, 0, 0.54 if tiny else 0.58, -0.022, lean)      # drawn on the glass, so it stays black
group("Magnifier", parts, spot, (0, -lean, 0), scale)

# --- Light and camera ---
def area(loc, energy, w, color=(1, 1, 1)):
    l = bpy.data.lights.new("Light", 'AREA')
    l.energy, l.size, l.color = energy, w, color
    o = bpy.data.objects.new("Light", l)
    o.location, o.rotation_euler = loc, (-Vector(loc)).to_track_quat('-Z', 'Y').to_euler()
    scene.collection.objects.link(o)


area((-3.4, -4.8, 4.6), 470, 1.8, (1, 0.95, 0.88))
area((5.0, -4.0, 1.0), 150, 3.5, (0.86, 0.93, 1))
area((2.0, 4.0, 4.5), 380, 2.0)
world = bpy.data.worlds.new("World")
scene.world = world
world.use_nodes = True
bg = next(n for n in world.node_tree.nodes if n.type == 'BACKGROUND')
bg.inputs[0].default_value, bg.inputs[1].default_value = (0.8, 0.84, 0.9, 1), 0.4

cam = bpy.data.objects.new("Camera", bpy.data.cameras.new("Camera"))
scene.collection.objects.link(cam)
cam.data.lens, cam.location = 80, (2.6, -9.2, 2.9)
cam.rotation_euler = (Vector((0.05, 0, 0.12)) - cam.location).to_track_quat('-Z', 'Y').to_euler()
scene.camera = cam
scene.render.engine = 'CYCLES'
scene.cycles.samples, scene.cycles.use_denoising = samples, True
# CUDA, not OptiX: OptiX compiles the edge wear shader for minutes on older drivers
prefs = bpy.context.preferences.addons['cycles'].preferences
try:
    prefs.compute_device_type = 'CUDA'
    prefs.get_devices()
    for d in prefs.devices:
        d.use = d.type == 'CUDA'
    if any(d.use for d in prefs.devices):
        scene.cycles.device = 'GPU'
except Exception as e:
    print("CPU:", e)
r = scene.render
r.film_transparent = True
r.use_stamp_filename = False                # no local folder names in the picture
r.resolution_x = r.resolution_y = size
r.image_settings.file_format, r.image_settings.color_mode = 'PNG', 'RGBA'
scene.view_settings.view_transform = 'Standard'
r.filepath = os.path.join(out, name_out + ".png")
bpy.ops.wm.save_as_mainfile(filepath=os.path.join(out, name_out + ".blend"))
bpy.ops.render.render(write_still=True)
print("DONE", scene.cycles.device)
