/*
 * Copyright (c) 2026 DNA Mobile Applications.
 * All rights reserved.
 *
 * This file is DroidBridge project code.
 * It is not part of Minecraft and does not grant rights to Minecraft,
 * Mojang, Microsoft, or any third-party project.
 *
 * Files written entirely by DNA Mobile Applications are proprietary unless
 * a file header or separate license notice states otherwise.
 */

package ca.dnamobile.droidbridgelauncher.modcompat;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

import ca.dnamobile.droidbridgelauncher.feature.log.Logging;
import ca.dnamobile.droidbridgelauncher.runtime.Logger;

/**
 * Android-only launch guards for desktop modpacks that assume desktop Java/AWT/audio/native media.
 *
 * The MCSX CurseForge pack is a good example: it includes optional menu/media/client visual mods
 * that crash or allocate huge native buffers on Android before the user reaches the title screen.
 * These guards disable only the known Android-incompatible optional pieces while leaving the core
 * gameplay/content mods enabled.
 */
public final class AndroidModpackCrashMitigation {
    private static final String TAG = "AndroidModpackCrash";
    private static final String DISABLED_SUFFIX = ".disabled";

    private AndroidModpackCrashMitigation() {
    }

    public static void prepare(@Nullable File gameDir) {
        if (gameDir == null) return;

        try {
            List<File> modsDirs = getCandidateModsDirs(gameDir);

            int disabledCount = 0;
            boolean hasEntityModelFeatures = hasEnabledModJar(modsDirs, "entity_model_features")
                    || hasEnabledModJar(modsDirs, "entitymodelfeatures");

            for (File modsDir : modsDirs) {
                File[] mods = modsDir.listFiles(file -> file.isFile()
                        && file.getName().toLowerCase(Locale.ROOT).endsWith(".jar"));
                if (mods == null) continue;

                for (File modJar : mods) {
                    String lower = modJar.getName().toLowerCase(Locale.ROOT);
                    String normalized = normalize(lower);
                    String reason = null;

                    if (normalized.contains("villagerarmor") && hasEntityModelFeatures) {
                        reason = "prevents Android/EMF model-layer crash: villagerarmor:illager#inner_armor";
                    } else if (normalized.contains("fmaudioextension") || normalized.startsWith("auudio") || normalized.contains("auudioforge")) {
                        reason = "prevents FancyMenu/Konkrete javax.sound.sampled Clip crash on Android";
                    } else if (normalized.startsWith("videoplayer") || normalized.contains("watermedia")) {
                        reason = "prevents unsupported VLC/native media discovery and WaterMedia native-buffer OOM on Android";
                    }

                    if (reason != null && disableJar(modJar, reason)) {
                        disabledCount++;
                    }
                }
            }

            disabledCount += disableDependentsOfAndroidDisabledMods(modsDirs);

            int disabledAudioFiles = disableFancyMenuAnimationAudio(gameDir);
            if (disabledAudioFiles > 0) {
                appendLog("Android modpack crash mitigation: disabled " + disabledAudioFiles + " FancyMenu animation audio file(s)");
            }

        } catch (Throwable throwable) {
            appendLog("Android modpack crash mitigation: failed: " + throwable);
            Logging.e(TAG, "Failed to apply Android modpack crash mitigation", throwable);
        }
    }


    /*
     * Do not auto-restore Sound Physics from *.jar.disabled here.
     *
     * InstanceDetailsActivity intentionally uses that same suffix when a user disables
     * any mod. Older DroidBridge builds also used it while working around Sound Physics,
     * so the filename alone cannot prove who disabled the jar. Treating every disabled
     * Sound Physics jar as legacy launcher state causes an explicit user choice to be
     * undone on every launch. Legacy copies can still be re-enabled manually from the
     * Instance content list, which preserves user intent.
     */

    /**
     * Turning off an Android-incompatible library must not leave a mod that hard-requires it.
     *
     * MCSX ships Drippy Loading Screen, which declares a mandatory dependency on Auudio. With
     * Auudio disabled, Forge's ModSorter reports the missing dependency and FML enters its
     * error state: Embeddium then logs "Could not find embeddium mod ... Skipping mixin
     * application" and the launch ends on a dependency error. Read the real mod ids from the
     * jars this mitigation disabled, then disable (also as *.jar.disabled) every enabled jar
     * whose metadata declares a mandatory dependency on one of them. Repeats so chains resolve.
     */
    private static int disableDependentsOfAndroidDisabledMods(@NonNull List<File> modsDirs) {
        java.util.Map<File, Set<String>> idsByJar = new java.util.LinkedHashMap<>();
        Set<String> missingIds = new LinkedHashSet<>();
        for (File modsDir : modsDirs) {
            File[] files = modsDir.listFiles(File::isFile);
            if (files == null) continue;
            for (File file : files) {
                String lower = file.getName().toLowerCase(Locale.ROOT);
                if (lower.endsWith(".jar")) {
                    idsByJar.put(file, ModpackPerformanceMode.readModIds(file));
                } else if (lower.endsWith(".jar" + DISABLED_SUFFIX) && isAndroidDisabledJarName(lower)) {
                    missingIds.addAll(ModpackPerformanceMode.readModIds(file));
                }
            }
        }
        for (Set<String> ids : idsByJar.values()) missingIds.removeAll(ids);
        if (missingIds.isEmpty()) return 0;

        java.util.Map<File, Set<String>> requiredByJar = new java.util.HashMap<>();
        int disabled = 0;
        for (int round = 0; round < 4 && !missingIds.isEmpty(); round++) {
            Set<String> newlyMissing = new LinkedHashSet<>();
            for (File jar : new ArrayList<>(idsByJar.keySet())) {
                Set<String> required = requiredByJar.get(jar);
                if (required == null) {
                    required = readMandatoryDependencies(jar);
                    requiredByJar.put(jar, required);
                }
                String missing = null;
                for (String id : required) {
                    if (missingIds.contains(id)) {
                        missing = id;
                        break;
                    }
                }
                if (missing == null) continue;
                if (disableJar(jar, "requires '" + missing
                        + "', which is turned off on Android; Forge would otherwise stop on a missing dependency")) {
                    disabled++;
                    newlyMissing.addAll(idsByJar.remove(jar));
                }
            }
            for (Set<String> ids : idsByJar.values()) newlyMissing.removeAll(ids);
            missingIds = newlyMissing;
        }
        return disabled;
    }

    private static boolean isAndroidDisabledJarName(@NonNull String lowerName) {
        String normalized = normalize(lowerName);
        return normalized.contains("fmaudioextension")
                || normalized.startsWith("auudio")
                || normalized.contains("auudioforge")
                || normalized.startsWith("videoplayer")
                || normalized.contains("watermedia")
                || normalized.contains("villagerarmor");
    }

    private static final Pattern TOML_MOD_ID = Pattern.compile("^modId\\s*=\\s*\"([^\"]+)\"");
    private static final Pattern TOML_MANDATORY = Pattern.compile("^mandatory\\s*=\\s*true\\b");
    private static final Pattern TOML_TYPE = Pattern.compile("^type\\s*=\\s*\"([^\"]+)\"");
    private static final Pattern FABRIC_DEPENDS = Pattern.compile("\"depends\"\\s*:\\s*\\{([^}]*)\\}");
    private static final Pattern JSON_KEY = Pattern.compile("\"([^\"]+)\"\\s*:");

    /** Mod ids this jar declares as required (Forge/NeoForge mods.toml, Fabric/Quilt "depends"). */
    @NonNull
    static Set<String> readMandatoryDependencies(@NonNull File jar) {
        Set<String> out = new LinkedHashSet<>();
        try (ZipFile zip = new ZipFile(jar)) {
            collectTomlDependencies(out, readEntry(zip, "META-INF/mods.toml"), false);
            collectTomlDependencies(out, readEntry(zip, "META-INF/neoforge.mods.toml"), true);
            String fabric = readEntry(zip, "fabric.mod.json");
            if (fabric != null) {
                Matcher depends = FABRIC_DEPENDS.matcher(fabric);
                if (depends.find()) {
                    Matcher key = JSON_KEY.matcher(depends.group(1));
                    while (key.find()) out.add(key.group(1).trim().toLowerCase(Locale.ROOT));
                }
            }
        } catch (Throwable ignored) {
            // Unreadable jar: never disable it on a guess.
        }
        out.remove("minecraft");
        out.remove("forge");
        out.remove("neoforge");
        out.remove("fabricloader");
        out.remove("java");
        return out;
    }

    private static void collectTomlDependencies(@NonNull Set<String> out, @Nullable String toml,
                                                boolean requiredByDefault) {
        if (toml == null) return;
        boolean inDependency = false;
        String modId = null;
        Boolean required = null;
        for (String raw : toml.split("\\r?\\n")) {
            String line = raw.trim();
            if (line.startsWith("[")) {
                if (inDependency && modId != null
                        && (required != null ? required : requiredByDefault)) {
                    out.add(modId);
                }
                inDependency = line.startsWith("[[dependencies");
                modId = null;
                required = null;
                continue;
            }
            if (!inDependency) continue;
            Matcher id = TOML_MOD_ID.matcher(line);
            if (id.find()) {
                modId = id.group(1).trim().toLowerCase(Locale.ROOT);
                continue;
            }
            if (TOML_MANDATORY.matcher(line).find()) {
                required = Boolean.TRUE;
                continue;
            }
            if (line.startsWith("mandatory")) {
                required = Boolean.FALSE;
                continue;
            }
            Matcher type = TOML_TYPE.matcher(line);
            if (type.find()) {
                required = "required".equalsIgnoreCase(type.group(1).trim());
            }
        }
        if (inDependency && modId != null && (required != null ? required : requiredByDefault)) {
            out.add(modId);
        }
    }

    @Nullable
    private static String readEntry(@NonNull ZipFile zip, @NonNull String name) throws IOException {
        ZipEntry entry = zip.getEntry(name);
        if (entry == null || entry.isDirectory()) return null;
        try (InputStream input = zip.getInputStream(entry);
             ByteArrayOutputStream output = new ByteArrayOutputStream()) {
            byte[] buffer = new byte[8192];
            int read;
            int total = 0;
            while ((read = input.read(buffer)) != -1) {
                total += read;
                if (total > 512 * 1024) return null;
                output.write(buffer, 0, read);
            }
            return new String(output.toByteArray(), StandardCharsets.UTF_8);
        }
    }

    @NonNull
    private static List<File> getCandidateModsDirs(@NonNull File gameDir) {
        Set<File> dirs = new LinkedHashSet<>();
        dirs.add(new File(gameDir, "mods"));

        File parent = gameDir.getParentFile();
        if (parent != null) dirs.add(new File(parent, "mods"));

        File minecraftRoot = findMinecraftRoot(gameDir);
        if (minecraftRoot != null) dirs.add(new File(minecraftRoot, "mods"));

        return new ArrayList<>(dirs);
    }

    @Nullable
    private static File findMinecraftRoot(@Nullable File start) {
        File cursor = start;
        while (cursor != null) {
            if (".minecraft".equals(cursor.getName())) return cursor;
            cursor = cursor.getParentFile();
        }
        return null;
    }

    private static boolean hasEnabledModJar(@NonNull List<File> modsDirs, @NonNull String needle) {
        String normalizedNeedle = normalize(needle);
        for (File modsDir : modsDirs) {
            File[] mods = modsDir.listFiles(file -> file.isFile()
                    && file.getName().toLowerCase(Locale.ROOT).endsWith(".jar"));
            if (mods == null) continue;
            for (File mod : mods) {
                if (normalize(mod.getName()).contains(normalizedNeedle)) return true;
            }
        }
        return false;
    }

    private static boolean disableJar(@NonNull File jarFile, @NonNull String reason) {
        File parent = jarFile.getParentFile();
        if (parent == null) return false;

        File disabledFile = new File(parent, jarFile.getName() + DISABLED_SUFFIX);
        if (disabledFile.exists()) {
            if (jarFile.delete()) {
                appendLog("Android modpack crash mitigation: removed duplicate enabled jar because disabled copy already exists: "
                        + jarFile.getName() + " (" + reason + ")");
                return true;
            }
            appendLog("Android modpack crash mitigation: disabled copy already exists but active jar could not be removed: "
                    + jarFile.getAbsolutePath());
            return false;
        }

        if (jarFile.renameTo(disabledFile)) {
            appendLog("Android modpack crash mitigation: disabled " + jarFile.getName()
                    + " -> " + disabledFile.getName() + " (" + reason + ")");
            return true;
        }

        appendLog("Android modpack crash mitigation: failed to disable " + jarFile.getAbsolutePath());
        return false;
    }

    private static int disableFancyMenuAnimationAudio(@NonNull File gameDir) {
        File fancyMenuDir = new File(new File(gameDir, "config"), "fancymenu");
        if (!fancyMenuDir.isDirectory()) return 0;
        return disableAudioFilesRecursive(fancyMenuDir, 0);
    }

    private static int disableAudioFilesRecursive(@NonNull File dir, int depth) {
        if (depth > 8) return 0;
        File[] files = dir.listFiles();
        if (files == null) return 0;

        int count = 0;
        for (File file : files) {
            if (file.isDirectory()) {
                count += disableAudioFilesRecursive(file, depth + 1);
                continue;
            }
            if (!file.isFile()) continue;

            String lower = file.getName().toLowerCase(Locale.ROOT);
            if (lower.endsWith(DISABLED_SUFFIX)) continue;
            if (!(lower.endsWith(".wav") || lower.endsWith(".ogg") || lower.endsWith(".mp3"))) continue;

            File disabled = new File(file.getParentFile(), file.getName() + DISABLED_SUFFIX);
            if (disabled.exists()) {
                if (file.delete()) count++;
            } else if (file.renameTo(disabled)) {
                count++;
            }
        }
        return count;
    }

    @NonNull
    private static String normalize(@NonNull String value) {
        return value.toLowerCase(Locale.ROOT)
                .replace("-", "")
                .replace("_", "")
                .replace(" ", "");
    }

    private static void appendLog(@NonNull String message) {
        try {
            Logger.appendToLog(stripTrailingLineBreaks(message));
        } catch (Throwable ignored) {
            Logging.i(TAG, message);
        }
    }

    @NonNull
    private static String stripTrailingLineBreaks(@NonNull String message) {
        int end = message.length();
        while (end > 0) {
            char c = message.charAt(end - 1);
            if (c != '\n' && c != '\r') break;
            end--;
        }
        return end == message.length() ? message : message.substring(0, end);
    }
}
