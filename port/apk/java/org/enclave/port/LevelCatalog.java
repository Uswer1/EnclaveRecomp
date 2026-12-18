package org.enclave.port;

import android.util.Log;

import java.io.File;
import java.io.FileInputStream;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * Campaign and level catalog derived from the shipped game data at run time.
 *
 * <p>The retail front end is dead code in this binary (see
 * {@code docs/evidence/oracle_menu_driver.md}), so the port builds its own
 * New Game screen.  The levels are <em>not</em> hardcoded: they are read from
 * {@code Sbz1/registry/Campaign.xrg}, the MOS text file the retail engine uses
 * for its campaign map.  That file defines:
 *
 * <ul>
 *   <li>{@code *campaigns { *light { *name Campaign of Light } *dark { ... } }}</li>
 *   <li>{@code *challenges { *l_m1 { *location Iellon *type mission
 *       *character paladin { *map Iellon_Dungeon *award challenge:l_m2 } ... } }}</li>
 *   <li>{@code *newgame_light { *campaign Light { *l_m1 } }}</li>
 * </ul>
 *
 * so the ordered mission chain is walked through the {@code *award
 * challenge:<next>} links, starting at the {@code *newgame_*} entry, exactly
 * like the engine's own campaign progression.  Each mission's {@code *map} is
 * the world name the engine console takes in {@code map "<name>"}.
 *
 * <p>The catalog is filtered by what is actually installed: a level is offered
 * only if its {@code .XW} exists in {@code Sbz1/Worlds}, and a campaign is
 * offered only if it still has at least one such level.  Campaigns whose data
 * is not shipped (there is only one {@code Sbz1} data directory, which holds
 * the worlds of both campaigns) simply disappear from the menu.
 *
 * <p>All parsing is ASCII-only: the MOS tree keywords and world names are
 * ASCII; the localised display strings in {@code StringTable_Eng.txt} are not
 * used (this install ships a Russian code-page string table).
 */
final class LevelCatalog {

    private static final String TAG = "EnclavePort";

    /** One playable mission of a campaign. */
    static final class Level {
        final String id;        /* challenge id, e.g. "l_m1" */
        final String location;  /* *location, e.g. "Iellon" */
        final String world;     /* *map: world name for `map "<world>"` */
        final String type;      /* *type, normally "mission" */

        Level(String id, String location, String world, String type) {
            this.id = id;
            this.location = location;
            this.world = world;
            this.type = type;
        }
    }

    /** A retail campaign (light or dark). */
    static final class Campaign {
        final String key;       /* "light" / "dark" */
        final String name;      /* *name, e.g. "Campaign of Light" */
        final List<Level> levels = new ArrayList<Level>();

        Campaign(String key, String name) {
            this.key = key;
            this.name = name;
        }
    }

    private LevelCatalog() {}

    /**
     * Reads {@code Sbz1/registry/Campaign.xrg} below {@code gameRoot} and
     * returns the installed campaigns in retail order.  Returns an empty list
     * when the game data is missing; never null.
     */
    static List<Campaign> load(File gameRoot) {
        List<Campaign> out = new ArrayList<Campaign>();
        Map<String, String> worlds = listWorlds(gameRoot);
        File xrg = resolve(gameRoot, "Sbz1/registry/Campaign.xrg");
        if (xrg == null) {
            Log.w(TAG, "menu: catalog: no Sbz1/registry/Campaign.xrg under "
                    + gameRoot + " (worlds=" + worlds.size() + ")");
            return fallback(worlds);
        }
        String text;
        try {
            text = readText(xrg);
        } catch (Throwable t) {
            Log.w(TAG, "menu: catalog: cannot read " + xrg + ": " + t);
            return fallback(worlds);
        }
        Node root = parse(stripComments(text));
        if (root == null) return fallback(worlds);

        Node campaignsNode = firstNode(root, "campaigns");
        Node challenges = firstNode(root, "challenges");
        if (campaignsNode == null || challenges == null) {
            Log.w(TAG, "menu: catalog: Campaign.xrg has no campaigns/challenges block");
            return fallback(worlds);
        }
        Map<String, Node> challengeById = new HashMap<String, Node>();
        for (Node c : challenges.kids) challengeById.put(c.key, c);

        for (Node ng : root.kids) {
            if (!ng.key.startsWith("newgame_")) continue;
            String key = ng.key.substring("newgame_".length());
            if ("gameplaytesting".equals(key)) continue;   /* dev campaign, not retail */
            Node campaignDef = firstNode(campaignsNode, key);
            if (campaignDef == null) continue;
            Node startBlock = firstNode(ng, "campaign");
            if (startBlock == null || startBlock.kids.isEmpty()) continue;
            Campaign campaign = new Campaign(key, childValue(campaignDef, "name"));
            String cur = startBlock.kids.get(0).key;
            List<String> seen = new ArrayList<String>();
            while (cur != null && challengeById.containsKey(cur)
                    && !seen.contains(cur)) {
                seen.add(cur);
                Node ch = challengeById.get(cur);
                String world = missionWorld(ch, worlds);
                if (world != null) {
                    campaign.levels.add(new Level(cur,
                            clean(childValue(ch, "location")),
                            world,
                            childValue(ch, "type")));
                }
                cur = nextChallenge(ch, challengeById);
            }
            if (!campaign.levels.isEmpty()) out.add(campaign);
            else Log.i(TAG, "menu: catalog: campaign " + key
                    + " has no installed level, hidden");
        }
        if (out.isEmpty()) return fallback(worlds);
        return out;
    }

    /** Small curated fallback used only when Campaign.xrg cannot be read. */
    private static List<Campaign> fallback(Map<String, String> worlds) {
        List<Campaign> out = new ArrayList<Campaign>();
        Campaign light = new Campaign("light", "Campaign of Light");
        addIfWorld(light, worlds, "Iellon", "Iellon_Dungeon", "l_m1");
        addIfWorld(light, worlds, "Iellon", "Iellon_Outpost_L", "l_m2");
        if (!light.levels.isEmpty()) out.add(light);
        Campaign dark = new Campaign("dark", "Campaign of Dark");
        addIfWorld(dark, worlds, "Zurana", "Zuranas_Mansion", "d_m1");
        if (!dark.levels.isEmpty()) out.add(dark);
        if (!out.isEmpty())
            Log.w(TAG, "menu: catalog: using the curated fallback list");
        return out;
    }

    private static void addIfWorld(Campaign c, Map<String, String> worlds,
                                   String location, String world, String id) {
        if (worlds.containsKey(world.toLowerCase(Locale.US)))
            c.levels.add(new Level(id, location, world, "mission"));
    }

    /**
     * The first {@code *map} of a mission that is installed, or null when the
     * mission has no shipped world.  The map lives inside a {@code *character}
     * block (one map per selectable character); the first available one wins.
     */
    private static String missionWorld(Node challenge, Map<String, String> worlds) {
        for (Node cn : challenge.kids) {
            if (!"character".equals(cn.key)) continue;
            Node m = firstNode(cn, "map");
            if (m == null) continue;
            String w = clean(m.value);
            if (worlds.containsKey(w.toLowerCase(Locale.US))) return w;
        }
        Node m = firstNode(challenge, "map");
        if (m != null) {
            String w = clean(m.value);
            if (worlds.containsKey(w.toLowerCase(Locale.US))) return w;
        }
        return null;
    }

    /** Follows {@code *award challenge:<next>} to the next mission of the chain. */
    private static String nextChallenge(Node challenge, Map<String, Node> known) {
        for (Node cn : challenge.kids) {
            if (!"character".equals(cn.key)) continue;
            for (Node a : cn.kids) {
                if (!"award".equals(a.key)) continue;
                int i = a.value.indexOf("challenge:");
                if (i < 0) continue;
                String s = a.value.substring(i + "challenge:".length());
                int end = s.length();
                for (int k = 0; k < s.length(); k++) {
                    char ch = s.charAt(k);
                    if (ch == ',' || Character.isWhitespace(ch)) { end = k; break; }
                }
                String id = s.substring(0, end).trim();
                if (known.containsKey(id)) return id;
            }
        }
        return null;
    }

    /** Lower-cased world name (without .XW) -> the name as shipped. */
    private static Map<String, String> listWorlds(File gameRoot) {
        Map<String, String> out = new HashMap<String, String>();
        File dir = resolve(gameRoot, "Sbz1/Worlds");
        if (dir == null) dir = resolve(gameRoot, "Worlds");
        File[] files = dir == null ? null : dir.listFiles();
        if (files == null) return out;
        for (File f : files) {
            String n = f.getName();
            String lower = n.toLowerCase(Locale.US);
            if (!lower.endsWith(".xw")) continue;
            out.put(lower.substring(0, lower.length() - 3), n);
        }
        return out;
    }

    /** Case-insensitive relative path resolution (Windows paths are folded). */
    private static File resolve(File base, String rel) {
        File cur = base;
        for (String part : rel.split("/")) {
            if (part.length() == 0) continue;
            File next = new File(cur, part);
            if (!next.exists()) {
                File[] list = cur.listFiles();
                if (list != null) {
                    for (File f : list) {
                        if (f.getName().equalsIgnoreCase(part)) { next = f; break; }
                    }
                }
            }
            if (!next.exists()) return null;
            cur = next;
        }
        return cur;
    }

    private static String readText(File f) throws Exception {
        byte[] buf = new byte[(int) f.length()];
        FileInputStream in = new FileInputStream(f);
        try {
            int off = 0;
            while (off < buf.length) {
                int n = in.read(buf, off, buf.length - off);
                if (n <= 0) break;
                off += n;
            }
        } finally {
            in.close();
        }
        /* ISO-8859-1 maps every byte to one char: the MOS structure stays
         * readable and non-ASCII values (none are used) stay untouched. */
        return new String(buf, "ISO-8859-1");
    }

    private static String stripComments(String text) {
        StringBuilder out = new StringBuilder(text.length());
        int i = 0, n = text.length();
        while (i < n) {
            int eol = text.indexOf('\n', i);
            if (eol < 0) eol = n;
            String line = text.substring(i, eol);
            int cut = line.indexOf("//");
            if (cut >= 0) line = line.substring(0, cut);
            out.append(line).append('\n');
            i = eol + 1;
        }
        return out.toString();
    }

    // ------------------------------------------------------------- MOS tree

    /** One {@code *key value} entry or {@code *key value { ... }} block. */
    private static final class Node {
        final String key;
        final String value;
        final List<Node> kids = new ArrayList<Node>();

        Node(String key, String value) {
            this.key = key;
            this.value = value;
        }
    }

    private static boolean isSpace(char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    }

    private static Node parse(String text) {
        Node root = new Node("", "");
        List<Node> stack = new ArrayList<Node>();
        stack.add(root);
        int i = 0, n = text.length();
        while (i < n) {
            char c = text.charAt(i);
            if (isSpace(c)) { i++; continue; }
            if (c == '}') {
                if (stack.size() > 1) stack.remove(stack.size() - 1);
                i++;
                continue;
            }
            if (c != '*') {
                while (i < n && text.charAt(i) != '\n') i++;
                continue;
            }
            i++;
            int ks = i;
            while (i < n && !isSpace(text.charAt(i)) && text.charAt(i) != '{') i++;
            String key = text.substring(ks, i);
            int vs = i;
            while (i < n && text.charAt(i) != '\n') i++;
            String value = text.substring(vs, i).trim();
            int m = i;
            while (m < n && isSpace(text.charAt(m))) m++;
            Node parent = stack.get(stack.size() - 1);
            if (m < n && text.charAt(m) == '{') {
                Node node = new Node(key, value);
                parent.kids.add(node);
                stack.add(node);
                i = m + 1;
            } else {
                parent.kids.add(new Node(key, value));
            }
        }
        return root;
    }

    private static Node firstNode(Node parent, String key) {
        for (Node k : parent.kids) if (key.equals(k.key)) return k;
        return null;
    }

    private static String childValue(Node parent, String key) {
        Node n = firstNode(parent, key);
        return n == null ? "" : n.value;
    }

    /** Removes a trailing comma and surrounding whitespace from a value. */
    private static String clean(String s) {
        s = s.trim();
        while (s.endsWith(",")) s = s.substring(0, s.length() - 1).trim();
        return s;
    }
}
