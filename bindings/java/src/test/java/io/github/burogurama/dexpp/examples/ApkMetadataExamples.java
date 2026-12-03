package io.github.burogurama.dexpp.examples;

import io.github.burogurama.dexpp.AnalysisContext;
import io.github.burogurama.dexpp.Apk;
import io.github.burogurama.dexpp.Certificate;
import io.github.burogurama.dexpp.Component;
import io.github.burogurama.dexpp.ComponentKind;
import io.github.burogurama.dexpp.DeclaredPermission;
import io.github.burogurama.dexpp.DexClass;
import io.github.burogurama.dexpp.InvalidApkException;
import io.github.burogurama.dexpp.Manifest;
import io.github.burogurama.dexpp.PathPermission;
import io.github.burogurama.dexpp.ResourceName;
import io.github.burogurama.dexpp.ResourceTable;
import io.github.burogurama.dexpp.ResourceValue;
import io.github.burogurama.dexpp.SigningInfo;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.Optional;
import java.util.OptionalInt;

/**
 * The examples of the guide "APK metadata". ExamplesTest runs them. Code outside the markers is not
 * shown: it sets up the variables that the earlier sections of the guide made.
 */
final class ApkMetadataExamples {
    private ApkMetadataExamples() {}

    static void manifest() throws IOException {
        // --8<-- [start:manifest]
        try (Apk apk = Apk.open(Path.of("../../tests/data/sample.apk"))) {
            Manifest manifest = apk.manifest().orElseThrow();

            System.out.println(manifest.packageName());
            // An attribute the manifest may leave out is an Optional, empty when it is not set.
            if (manifest.versionCode().isPresent() && manifest.versionName().isPresent()) {
                System.out.println("version: " + manifest.versionCode().getAsLong() + " "
                        + manifest.versionName().get());
            }
            if (manifest.minSdk().isPresent() && manifest.targetSdk().isPresent()) {
                System.out.println("sdk: " + manifest.minSdk().getAsLong() + " to "
                        + manifest.targetSdk().getAsLong());
            }
            System.out.println("uses: " + manifest.permissions());
            for (DeclaredPermission permission : manifest.declaredPermissions()) {
                System.out.println("declares: " + permission.name());
            }
            if (manifest.debuggable().isPresent() && manifest.allowBackup().isPresent()) {
                System.out.println("debuggable: " + manifest.debuggable().get()
                        + " allow backup: " + manifest.allowBackup().get());
            }
        }
        // --8<-- [end:manifest]
    }

    static void components() throws IOException {
        try (Apk apk = Apk.open(Path.of("../../tests/data/sample.apk"))) {
            Manifest manifest = apk.manifest().orElseThrow();
            // --8<-- [start:components]
            for (Component component : manifest.components()) {
                String state = component.isExported() ? "exported" : "private";
                System.out.println(component.kind() + " " + component.name() + " " + state);
            }

            List<Component> activities = manifest.componentsOf(ComponentKind.ACTIVITY);
            Component launcher = activities.get(0);
            System.out.println(launcher.intentFilters().get(0).actions());
            // --8<-- [end:components]
        }
    }

    static void reachable() throws IOException {
        // --8<-- [start:reachable]
        try (Apk guardedApk = Apk.open(Path.of("../../tests/data/reachable.apk"))) {
            Manifest guarded = guardedApk.manifest().orElseThrow();
            System.out.println("<application> requires "
                    + guarded.applicationPermission().orElse("nothing"));

            for (Component component : guarded.components()) {
                if (component.isExported() && !component.isReachable()) {
                    String permission = component.permission().orElseThrow();
                    OptionalInt level = guarded.declaredPermissionProtectionLevel(permission);
                    String source = component.permissionInherited() ? "the application's" : "its own";
                    String name = component.name().substring(component.name().lastIndexOf('.') + 1);
                    System.out.printf("%s is guarded by %s %s (level %d)%n",
                            name, source, permission, level.getAsInt());
                }
            }

            long reachable = guarded.components().stream().filter(Component::isReachable).count();
            System.out.println(reachable + " of " + guarded.components().size()
                    + " components are reachable");
        }
        // --8<-- [end:reachable]
    }

    static void providers() throws IOException {
        try (Apk guardedApk = Apk.open(Path.of("../../tests/data/reachable.apk"))) {
            Manifest guarded = guardedApk.manifest().orElseThrow();
            // --8<-- [start:providers]
            for (Component provider : guarded.componentsOf(ComponentKind.PROVIDER)) {
                String name = provider.name().substring(provider.name().lastIndexOf('.') + 1);
                System.out.println(name + ": read " + provider.readPermission().orElse("none")
                        + ", write " + provider.writePermission().orElse("none"));
                System.out.println("  reachable: " + provider.isReachable());
            }
            // --8<-- [end:providers]
        }
    }

    static void pathPermissions() throws IOException {
        try (Apk guardedApk = Apk.open(Path.of("../../tests/data/reachable.apk"))) {
            Manifest guarded = guardedApk.manifest().orElseThrow();
            // --8<-- [start:path_permissions]
            for (Component provider : guarded.componentsOf(ComponentKind.PROVIDER)) {
                String name = provider.name().substring(provider.name().lastIndexOf('.') + 1);
                for (PathPermission rule : provider.pathPermissions()) {
                    System.out.println(name + ": " + rule.match() + " " + rule.path());
                    System.out.println("  read " + rule.readPermission().orElse("none")
                            + ", write " + rule.writePermission().orElse("none"));
                }
                if (!provider.pathPermissions().isEmpty()) {
                    System.out.println("  reachable: " + provider.isReachable());
                }
            }
            // --8<-- [end:path_permissions]
        }
    }

    static void providerDefault() throws IOException {
        try (Apk guardedApk = Apk.open(Path.of("../../tests/data/reachable.apk"))) {
            Manifest guarded = guardedApk.manifest().orElseThrow();
            // --8<-- [start:provider_default]
            System.out.println("targets API " + guarded.targetSdk().orElseThrow());
            for (Component provider : guarded.componentsOf(ComponentKind.PROVIDER)) {
                if (!provider.name().equals("com.dexpp.reach.DefaultProvider")) {
                    continue;
                }
                System.out.println("intent filters: " + provider.intentFilters().size());
                System.out.println("exported: " + provider.exported()
                        + ", default: " + provider.exportedDefault());
                System.out.println("isExported: " + provider.isExported());
            }
            // --8<-- [end:provider_default]
        }
    }

    static void aliases() throws IOException {
        try (Apk guardedApk = Apk.open(Path.of("../../tests/data/reachable.apk"))) {
            Manifest guarded = guardedApk.manifest().orElseThrow();
            // --8<-- [start:aliases]
            for (Component activity : guarded.componentsOf(ComponentKind.ACTIVITY)) {
                if (activity.targetActivity().isEmpty()) {
                    continue;
                }
                String name = activity.name().substring(activity.name().lastIndexOf('.') + 1);
                String target = activity.targetActivity().get();
                target = target.substring(target.lastIndexOf('.') + 1);
                System.out.println(name + " starts " + target);
                System.out.println("  permission " + activity.permission().orElse("none")
                        + ", reachable " + activity.isReachable());
            }
            // --8<-- [end:aliases]
        }
    }

    static void resources() throws IOException {
        try (Apk apk = Apk.open(Path.of("../../tests/data/sample.apk"))) {
            // --8<-- [start:resources]
            ResourceTable table = apk.resources().orElseThrow();

            int appName = table.idOf("string", "app_name").orElseThrow();
            ResourceName name = table.nameOf(appName).orElseThrow();

            System.out.printf("%#x %s %s %s%n",
                    appName, name.packageName(), name.type(), name.entry());
            System.out.println(table.resolveString(appName));
            System.out.println(apk.resolveString(appName));
            // --8<-- [end:resources]
        }
    }

    static void variants() throws IOException {
        // --8<-- [start:variants]
        try (Apk refsApk = Apk.open(Path.of("../../tests/data/refs.apk"))) {
            Manifest refs = refsApk.manifest().orElseThrow();
            ResourceTable refsTable = refsApk.resources().orElseThrow();

            Component variant = refs.components().stream()
                    .filter((Component c) -> c.name().equals("com.dexpp.refs.VariantActivity"))
                    .findFirst()
                    .orElseThrow();
            System.out.println("exported: " + variant.exported().orElseThrow()
                    + " varies: " + variant.exportedVaries());
            System.out.println("isExported: " + variant.isExported());

            // The values behind the reference, one per configuration.
            int reference = variant.exportedReference().orElseThrow();
            for (ResourceValue value : refsTable.values(reference)) {
                String configuration =
                        value.configuration().isEmpty() ? "default" : value.configuration();
                System.out.println(configuration + " " + value.asBool().orElseThrow());
            }

            System.out.println("debuggable: " + refs.debuggable().orElseThrow()
                    + " varies: " + refs.debuggableVaries());
        }
        // --8<-- [end:variants]
    }

    static void textReferences() throws IOException {
        try (Apk refsApk = Apk.open(Path.of("../../tests/data/refs.apk"))) {
            Manifest refs = refsApk.manifest().orElseThrow();
            // --8<-- [start:text_references]
            for (Component component : refs.components()) {
                if (component.permissionReference().isEmpty()) {
                    continue;
                }
                String name = component.name();
                String shortName = name.substring(name.lastIndexOf('.') + 1);
                String permission = component.permission().orElse("none");
                System.out.println(shortName + ": " + permission
                        + ", reachable: " + component.isReachable());
            }
            // --8<-- [end:text_references]
        }
    }

    static void nullValues() throws IOException {
        try (Apk refsApk = Apk.open(Path.of("../../tests/data/refs.apk"))) {
            Manifest refs = refsApk.manifest().orElseThrow();
            // --8<-- [start:null_values]
            for (String name : List.of("NullActivity", "NullFilteredActivity", "ThemeActivity")) {
                Component c = refs.components().stream()
                        .filter((Component each) -> each.name().equals("com.dexpp.refs." + name))
                        .findFirst()
                        .orElseThrow();
                String exported = c.exported().map(String::valueOf).orElse("absent");
                System.out.println(name + ": exported " + exported
                        + ", reference " + c.exportedReference().isPresent()
                        + ", unknown " + c.exportedUnknown()
                        + ", isExported " + c.isExported());
            }
            // --8<-- [end:null_values]
        }
    }

    static void signing() throws IOException {
        // --8<-- [start:signing]
        try (Apk signedApk = Apk.open(Path.of("../../tests/data/signed.apk"))) {
            SigningInfo signing = signedApk.signing();

            System.out.println("signed: " + signing.isSigned());
            System.out.println("v1: " + signing.v1() + " v2: " + signing.v2()
                    + " v3: " + signing.v3());
            for (Certificate certificate : signing.certificates()) {
                System.out.println(certificate.subject());
                System.out.println("valid " + certificate.notBefore()
                        + " to " + certificate.notAfter());
                System.out.println("sha256 " + certificate.sha256Hex());
            }
        }
        // --8<-- [end:signing]
    }

    static void entries() throws IOException {
        try (Apk apk = Apk.open(Path.of("../../tests/data/sample.apk"))) {
            // --8<-- [start:entries]
            List<String> entries = apk.entries();
            System.out.println(entries);

            byte[] classesDex = apk.read("classes.dex").orElseThrow();
            System.out.println(classesDex.length + " bytes of classes.dex");
            // --8<-- [end:entries]
        }
    }

    static void memory() throws IOException {
        // --8<-- [start:memory]
        // The bytes can come from anywhere: a download, an upload, a database.
        byte[] data = Files.readAllBytes(Path.of("../../tests/data/sample.apk"));

        try (Apk inMemory = Apk.fromBytes(data, "sample.apk")) {
            System.out.println(inMemory.packageName().orElseThrow());

            // analysis(1) keeps all the work on the calling thread.
            try (AnalysisContext code = inMemory.analysis(1)) {
                List<String> descriptors = new ArrayList<>();
                for (DexClass cls : code.classes()) {
                    descriptors.add(cls.descriptor());
                }
                System.out.println("classes: " + descriptors);
            }
        }

        // The label starts the error messages, where Apk.open puts the path.
        byte[] notAnApk = "not an apk".getBytes(StandardCharsets.US_ASCII);
        try (Apk broken = Apk.fromBytes(notAnApk, "upload.apk")) {
            System.out.println(broken.entries());
        } catch (InvalidApkException e) {
            System.out.println("InvalidApkException: " + e.getMessage());
        }
        // --8<-- [end:memory]
    }

    static void damaged() throws IOException {
        // --8<-- [start:damaged]
        // app.apk holds a few bytes of text under the name AndroidManifest.xml, and it has no
        // resources.arsc.
        byte[] damagedData = Files.readAllBytes(Path.of("../../tests/data/app.apk"));
        try (Apk damaged = Apk.fromBytes(damagedData, "app.apk")) {
            // No resource table in the archive: an empty value, and no error.
            Optional<ResourceTable> damagedTable = damaged.resources();
            System.out.println("has a resource table: " + damagedTable.isPresent());

            // A manifest that is there but cannot be decoded: an error.
            try {
                Optional<Manifest> manifest = damaged.manifest();
                System.out.println(manifest.isPresent());
            } catch (InvalidApkException e) {
                System.out.println("InvalidApkException: " + e.getMessage());
            }
        }
        // --8<-- [end:damaged]
    }
}
