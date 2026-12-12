/* cube's vanilla entity dump: every entity model layer of a Minecraft client jar
   (LayerDefinitions.createRoots) and every keyframe animation in
   net.minecraft.client.animation.definitions, written as cube entity files.

   java EntityDump.java CLIENT_JAR VERSION_JSON OUT_DIR TEXTURE_ROOT
     VERSION_JSON: Mojang's version file for the jar; its libraries are found in local
     caches (gradle, Prism, the launcher, ~/.cache/cube/libraries) or downloaded there
     OUT_DIR: receives NAME.json per layer (cube's entity format)
     TEXTURE_ROOT: assets/minecraft/textures, used to guess each layer's texture

   Only the JDK is needed to compile this; Minecraft is loaded by reflection. */

import java.io.*;
import java.lang.reflect.*;
import java.net.*;
import java.nio.file.*;
import java.util.*;
import java.util.jar.*;

public class EntityDump {
    static ClassLoader cl;

    static Object get(Object o, String field) throws Exception {
        for (Class<?> c = o.getClass(); c != null; c = c.getSuperclass()) {
            try {
                Field f = c.getDeclaredField(field);
                f.setAccessible(true);
                return f.get(o);
            } catch (NoSuchFieldException e) { /* up */ }
        }
        throw new NoSuchFieldException(o.getClass().getName() + "." + field);
    }
    static float fl(Object o, String m) throws Exception {
        Method mm = o.getClass().getMethod(m);
        mm.setAccessible(true);
        return ((Number) mm.invoke(o)).floatValue();
    }

    static String num(double v) {
        if (Math.abs(v - Math.rint(v)) < 1e-6) return Long.toString(Math.round(v));
        String s = String.format(Locale.ROOT, "%.4f", v);
        s = s.replaceAll("0+$", "");
        return s.endsWith(".") ? s.substring(0, s.length() - 1) : s;
    }
    static String q(String s) { return "\"" + s.replace("\\", "\\\\").replace("\"", "\\\"") + "\""; }
    static String v3(double a, double b, double c) { return "[" + num(a) + ", " + num(b) + ", " + num(c) + "]"; }

    static void part(StringBuilder o, Object pd, String ind) throws Exception {
        Object pose = get(pd, "partPose");
        double x = fl(pose, "x"), y = fl(pose, "y"), z = fl(pose, "z");
        double rx = Math.toDegrees(fl(pose, "xRot")), ry = Math.toDegrees(fl(pose, "yRot")), rz = Math.toDegrees(fl(pose, "zRot"));
        double sx = fl(pose, "xScale"), sy = fl(pose, "yScale"), sz = fl(pose, "zScale");
        List<String> fields = new ArrayList<>();
        fields.add("\"pivot\": " + v3(x, y, z));
        if (rx != 0 || ry != 0 || rz != 0) fields.add("\"rotation\": " + v3(rx, ry, rz));
        if (sx != 1 || sy != 1 || sz != 1) fields.add("\"scale\": " + v3(sx, sy, sz));
        @SuppressWarnings("unchecked") List<Object> cubes = (List<Object>) get(pd, "cubes");
        if (!cubes.isEmpty()) {
            StringBuilder c = new StringBuilder("\"cubes\": [");
            for (int i = 0; i < cubes.size(); i++) {
                Object cd = cubes.get(i);
                Object org = get(cd, "origin"), dim = get(cd, "dimensions"), grow = get(cd, "grow"), uv = get(cd, "texCoord"), ts = get(cd, "texScale");
                boolean mirror = (Boolean) get(cd, "mirror");
                @SuppressWarnings("unchecked") Set<Object> vis = (Set<Object>) get(cd, "visibleFaces");
                c.append(i == 0 ? "\n" : ",\n").append(ind).append("    {\"uv\": [").append(num(fl(uv, "u"))).append(", ").append(num(fl(uv, "v")))
                 .append("], \"from\": ").append(v3(fl(org, "x"), fl(org, "y"), fl(org, "z")))
                 .append(", \"size\": ").append(v3(fl(dim, "x"), fl(dim, "y"), fl(dim, "z")));
                double gx = (Float) get(grow, "growX"), gy = (Float) get(grow, "growY"), gz = (Float) get(grow, "growZ");
                if (gx != 0 || gy != 0 || gz != 0) {
                    if (gx == gy && gy == gz) c.append(", \"inflate\": ").append(num(gx));
                    else c.append(", \"inflate\": ").append(v3(gx, gy, gz));
                }
                if (mirror) c.append(", \"mirror\": true");
                if (fl(ts, "u") != 1 || fl(ts, "v") != 1) c.append(", \"uv_scale\": [").append(num(fl(ts, "u"))).append(", ").append(num(fl(ts, "v"))).append("]");
                if (vis.size() != 6) {
                    List<String> fs = new ArrayList<>();
                    for (Object d : vis) fs.add(q(d.toString().toLowerCase(Locale.ROOT)));
                    c.append(", \"faces\": ").append(fs);
                }
                c.append("}");
            }
            c.append("\n").append(ind).append("  ]");
            fields.add(c.toString());
        }
        @SuppressWarnings("unchecked") Map<String, Object> ch = (Map<String, Object>) get(pd, "children");
        if (!ch.isEmpty()) {
            StringBuilder c = new StringBuilder("\"children\": {");
            int k = 0;
            for (Map.Entry<String, Object> e : ch.entrySet()) {
                c.append(k++ == 0 ? "\n" : ",\n").append(ind).append("    ").append(q(e.getKey())).append(": ");
                part(c, e.getValue(), ind + "    ");
            }
            c.append("\n").append(ind).append("  }");
            fields.add(c.toString());
        }
        o.append("{\n");
        for (int i = 0; i < fields.size(); i++) o.append(ind).append("  ").append(fields.get(i)).append(i + 1 < fields.size() ? ",\n" : "\n");
        o.append(ind).append("}");
    }

    /* animations: class name minus Animation, snake-cased -> the layer they belong to */
    static Map<String, StringBuilder> anims = new HashMap<>();

    static String snake(String s) {
        return s.replaceAll("([a-z])([A-Z])", "$1_$2").toLowerCase(Locale.ROOT);
    }

    static void dumpAnimations(String jar) throws Exception {
        Class<?> targets = Class.forName("net.minecraft.client.animation.AnimationChannel$Targets", true, cl);
        Object POS = targets.getField("POSITION").get(null), ROT = targets.getField("ROTATION").get(null), SCL = targets.getField("SCALE").get(null);
        Class<?> interps = Class.forName("net.minecraft.client.animation.AnimationChannel$Interpolations", true, cl);
        Object LIN = interps.getField("LINEAR").get(null);
        Class<?> defc = Class.forName("net.minecraft.client.animation.AnimationDefinition", true, cl);
        try (JarFile jf = new JarFile(jar)) {
            for (Enumeration<JarEntry> en = jf.entries(); en.hasMoreElements(); ) {
                String n = en.nextElement().getName();
                if (!n.startsWith("net/minecraft/client/animation/definitions/") || !n.endsWith(".class") || n.contains("$") || n.contains("package-info")) continue;
                String cn = n.substring(0, n.length() - 6).replace('/', '.');
                Class<?> c = Class.forName(cn, true, cl);
                String key = snake(c.getSimpleName().replaceAll("Animation$", ""));
                if (key.startsWith("baby_")) key = key.substring(5) + "_baby"; /* BabyArmadilloAnimation -> armadillo_baby */
                StringBuilder sb = anims.computeIfAbsent(key, k -> new StringBuilder());
                for (Field f : c.getDeclaredFields()) {
                    if (!Modifier.isStatic(f.getModifiers()) || f.getType() != defc) continue;
                    f.setAccessible(true);
                    Object def = f.get(null);
                    String an = f.getName().toLowerCase(Locale.ROOT);
                    float len = fl(def, "lengthInSeconds");
                    boolean loop = (Boolean) defc.getMethod("looping").invoke(def);
                    @SuppressWarnings("unchecked") Map<String, List<Object>> bones = (Map<String, List<Object>>) defc.getMethod("boneAnimations").invoke(def);
                    if (sb.length() > 0) sb.append(",\n");
                    sb.append("    ").append(q(an)).append(": {\"length\": ").append(num(len)).append(", \"loop\": ").append(loop).append(", \"bones\": {");
                    int bi = 0;
                    for (Map.Entry<String, List<Object>> b : new TreeMap<>(bones).entrySet()) {
                        sb.append(bi++ == 0 ? "\n" : ",\n").append("      ").append(q(b.getKey())).append(": {");
                        int ci = 0;
                        for (Object chn : b.getValue()) {
                            Object tg = chn.getClass().getMethod("target").invoke(chn);
                            Object[] kf = (Object[]) chn.getClass().getMethod("keyframes").invoke(chn);
                            String tn = tg == POS ? "position" : tg == ROT ? "rotation" : tg == SCL ? "scale" : "?";
                            sb.append(ci++ == 0 ? "" : ", ").append(q(tn)).append(": [");
                            for (int i = 0; i < kf.length; i++) {
                                Object k = kf[i];
                                float t = fl(k, "timestamp");
                                Object pre = k.getClass().getMethod("preTarget").invoke(k), post = k.getClass().getMethod("postTarget").invoke(k);
                                Object ip = k.getClass().getMethod("interpolation").invoke(k);
                                double[] a = authored(tn, fl(post, "x"), fl(post, "y"), fl(post, "z"));
                                double[] p = authored(tn, fl(pre, "x"), fl(pre, "y"), fl(pre, "z"));
                                sb.append(i == 0 ? "" : ", ").append("[").append(num(t)).append(", ").append(v3(a[0], a[1], a[2]));
                                if (ip != LIN) sb.append(", \"catmullrom\"");
                                if (p[0] != a[0] || p[1] != a[1] || p[2] != a[2]) sb.append(ip != LIN ? "" : ", \"linear\"").append(", ").append(v3(p[0], p[1], p[2]));
                                sb.append("]");
                            }
                            sb.append("]");
                        }
                        sb.append("}");
                    }
                    sb.append("\n    }}");
                }
            }
        }
    }

    /* back to the values as written in the Java (degreeVec / posVec / scaleVec) */
    static double[] authored(String t, double x, double y, double z) {
        if (t.equals("rotation")) return new double[]{Math.toDegrees(x), Math.toDegrees(y), Math.toDegrees(z)};
        if (t.equals("position")) return new double[]{x, -y, z};
        if (t.equals("scale")) return new double[]{x + 1, y + 1, z + 1};
        return new double[]{x, y, z};
    }

    static String texture(Path root, String model, String layer) {
        String m = model;
        List<String> c = new ArrayList<>();
        c.add("entity/" + m + "/" + m);
        c.add("entity/" + m);
        String[] parts = m.split("_");
        if (parts.length > 1) {
            c.add("entity/" + parts[parts.length - 1] + "/" + m);
            c.add("entity/" + parts[0] + "/" + m);
            c.add("entity/" + parts[0] + "/" + parts[0]);
            c.add("entity/" + parts[parts.length - 1] + "/" + parts[parts.length - 1]);
        }
        for (String s : c) if (Files.exists(root.resolve(s + ".png"))) return "minecraft:" + s;
        /* named like the model one or two folders down (husk -> entity/zombie/husk); not equipment/,
           where trader_llama is the decor layer */
        try (var st = Files.walk(root.resolve("entity"), 3)) {
            Optional<String> p = st.filter(x -> x.getFileName().toString().equals(m + ".png"))
                .map(x -> root.relativize(x).toString().replace('\\', '/'))
                .filter(x -> !x.startsWith("entity/equipment/") && x.split("/").length >= 3)
                .sorted().findFirst();
            if (p.isPresent()) return "minecraft:" + p.get().substring(0, p.get().length() - 4);
        } catch (IOException e) { /* none */ }
        /* any texture under entity/MODEL/ */
        Path d = root.resolve("entity/" + m);
        if (Files.isDirectory(d)) {
            try (var st = Files.list(d)) {
                Optional<Path> p = st.filter(x -> x.toString().endsWith(".png")).sorted().findFirst();
                if (p.isPresent()) {
                    String f = p.get().getFileName().toString();
                    return "minecraft:entity/" + m + "/" + f.substring(0, f.length() - 4);
                }
            } catch (IOException e) { /* none */ }
        }
        return null;
    }

    /* the version file's library artifacts (no natives), found locally or downloaded */
    static List<Path> libraries(Path versionJson) throws Exception {
        String js = Files.readString(versionJson);
        String home = System.getProperty("user.home");
        Path cache = Paths.get(home, ".cache/cube/libraries");
        Path[] roots = {cache, Paths.get(home, "Library/Application Support/PrismLauncher/libraries"),
                        Paths.get(home, ".local/share/PrismLauncher/libraries"), Paths.get(home, ".minecraft/libraries"),
                        Paths.get(home, "Library/Application Support/minecraft/libraries")};
        Path gradle = Paths.get(home, ".gradle/caches/modules-2/files-2.1");
        List<Path> out = new ArrayList<>();
        java.util.regex.Matcher m = java.util.regex.Pattern.compile("\"artifact\"\\s*:\\s*\\{([^}]*)\\}").matcher(js);
        Set<String> seen = new HashSet<>();
        while (m.find()) {
            String body = m.group(1);
            java.util.regex.Matcher pm = java.util.regex.Pattern.compile("\"path\"\\s*:\\s*\"([^\"]+)\"").matcher(body);
            java.util.regex.Matcher um = java.util.regex.Pattern.compile("\"url\"\\s*:\\s*\"([^\"]+)\"").matcher(body);
            if (!pm.find()) continue;
            String path = pm.group(1);
            if (path.contains("natives") || !seen.add(path)) continue;
            Path found = null;
            for (Path r : roots) if (Files.isRegularFile(r.resolve(path))) { found = r.resolve(path); break; }
            if (found == null) { /* gradle: group/artifact/version/HASH/file */
                String[] seg = path.split("/");
                if (seg.length >= 4) {
                    String file = seg[seg.length - 1], ver = seg[seg.length - 2], art = seg[seg.length - 3];
                    String group = String.join(".", Arrays.copyOf(seg, seg.length - 3));
                    Path d = gradle.resolve(group).resolve(art).resolve(ver);
                    if (Files.isDirectory(d)) try (var st = Files.walk(d, 2)) {
                        found = st.filter(x -> x.getFileName().toString().equals(file)).findFirst().orElse(null);
                    }
                }
            }
            if (found == null && um.find()) {
                Path dst = cache.resolve(path);
                Files.createDirectories(dst.getParent());
                System.err.println("downloading " + path);
                try (InputStream in = URI.create(um.group(1)).toURL().openStream()) { Files.copy(in, dst, StandardCopyOption.REPLACE_EXISTING); }
                found = dst;
            }
            if (found != null) out.add(found);
        }
        return out;
    }

    public static void main(String[] a) throws Exception {
        if (a.length < 4) { System.err.println("usage: EntityDump CLIENT_JAR VERSION_JSON OUT_DIR TEXTURE_ROOT"); System.exit(2); }
        List<URL> urls = new ArrayList<>();
        urls.add(Paths.get(a[0]).toUri().toURL());
        for (Path l : libraries(Paths.get(a[1]))) urls.add(l.toUri().toURL());
        cl = new URLClassLoader(urls.toArray(new URL[0]), ClassLoader.getPlatformClassLoader());
        Thread.currentThread().setContextClassLoader(cl);
        Path out = Paths.get(a[2]), texRoot = Paths.get(a[3]);
        Files.createDirectories(out);
        try { dumpAnimations(a[0]); } catch (Throwable t) { System.err.println("animations: " + t); }
        Class<?> ld = Class.forName("net.minecraft.client.model.geom.LayerDefinitions", true, cl);
        @SuppressWarnings("unchecked") Map<Object, Object> roots = (Map<Object, Object>) ld.getMethod("createRoots").invoke(null);
        int n = 0;
        Set<String> used = new HashSet<>(), names = new HashSet<>();
        for (Map.Entry<Object, Object> e : roots.entrySet()) {
            Object loc = e.getKey();
            Object id = loc.getClass().getMethod("model").invoke(loc);
            String path = (String) id.getClass().getMethod("getPath").invoke(id);
            String layer = (String) loc.getClass().getMethod("layer").invoke(loc);
            String name = layer.equals("main") ? path : path + "_" + layer;
            name = name.replaceAll("[^a-z0-9_./-]", "_");
            if (!names.add(name)) { /* two layers map to one name: keep both */
                name = path + "__" + layer;
                names.add(name);
            }
            Object def = e.getValue();
            Object mat = get(def, "material"), mesh = get(def, "mesh");
            int tw = (Integer) get(mat, "xTexSize"), th = (Integer) get(mat, "yTexSize");
            Object root = mesh.getClass().getMethod("getRoot").invoke(mesh);
            StringBuilder o = new StringBuilder("{\n");
            o.append("  \"layer\": ").append(q("minecraft:" + path + "#" + layer)).append(",\n");
            String tex = texture(texRoot, path, layer);
            if (tex != null) o.append("  \"texture\": ").append(q(tex)).append(",\n");
            o.append("  \"texture_size\": [").append(tw).append(", ").append(th).append("],\n");
            StringBuilder p = new StringBuilder();
            @SuppressWarnings("unchecked") Map<String, Object> ch = (Map<String, Object>) get(root, "children");
            int k = 0;
            o.append("  \"parts\": {");
            for (Map.Entry<String, Object> c : ch.entrySet()) {
                o.append(k++ == 0 ? "\n" : ",\n").append("    ").append(q(c.getKey())).append(": ");
                part(o, c.getValue(), "    ");
            }
            o.append("\n  }");
            StringBuilder an = layer.equals("main") ? anims.get(path) : null;
            if (an != null && an.length() > 0) { o.append(",\n  \"animations\": {\n").append(an).append("\n  }"); used.add(path); }
            o.append("\n}\n");
            Path f = out.resolve(name + ".json");
            Files.createDirectories(f.getParent());
            Files.writeString(f, o.toString());
            n++;
        }
        for (String k : anims.keySet()) if (!used.contains(k)) System.err.println("animations without a model layer: " + k);
        System.out.println(n + " entity layers");
    }
}
