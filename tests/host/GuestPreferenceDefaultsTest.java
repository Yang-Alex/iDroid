package dev.idroid.panel;

import java.io.File;
import java.io.StringReader;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.attribute.PosixFilePermissions;
import java.util.Arrays;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.Callable;
import java.util.concurrent.Executors;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Future;
import javax.xml.parsers.DocumentBuilderFactory;
import org.w3c.dom.Document;
import org.w3c.dom.Element;
import org.xml.sax.InputSource;

/** Host regression: publish a complete absent domain, never replace guest preferences. */
public final class GuestPreferenceDefaultsTest {
    private static void check(boolean ok, String message) {
        if (!ok) throw new AssertionError(message);
    }
    public static void main(String[] args) throws Exception {
        Path root = Files.createTempDirectory("idroid-preference-defaults-");
        try {
            check(GuestPreferenceDefaults.install(root.toFile()), "first install creates domain");
            Path domain = root.resolve(GuestPreferenceDefaults.OFFLINE_DOMAIN);
            byte[] initial = Files.readAllBytes(domain);
            DocumentBuilderFactory factory = DocumentBuilderFactory.newInstance();
            factory.setFeature("http://xml.org/sax/features/external-general-entities", false);
            factory.setFeature("http://xml.org/sax/features/external-parameter-entities", false);
            javax.xml.parsers.DocumentBuilder parser = factory.newDocumentBuilder();
            parser.setEntityResolver((publicId, systemId) -> new InputSource(new StringReader("")));
            Document plist = parser.parse(domain.toFile());
            check(plist.getDocumentElement().getTagName().equals("plist"), "valid plist document");
            check(plist.getElementsByTagName("key").getLength() == 1 &&
                    plist.getElementsByTagName("key").item(0).getTextContent().equals("Offline Dictation Status"),
                    "only offline inventory is initialized");
            Element inventory = (Element) plist.getElementsByTagName("dict").item(1);
            check(!inventory.hasChildNodes(), "inventory advertises no downloaded models");
            check(Files.getPosixFilePermissions(domain).equals(PosixFilePermissions.fromString("rw-r--r--")),
                    "guest can read domain");
            check(!GuestPreferenceDefaults.install(root.toFile()) && Arrays.equals(initial, Files.readAllBytes(domain)),
                    "second install preserves exact bytes");
            byte[] existing = {1, 7, 3, 9};
            Files.write(domain, existing);
            check(!GuestPreferenceDefaults.install(root.toFile()) && Arrays.equals(existing, Files.readAllBytes(domain)),
                    "even unknown existing domain format remains untouched");
            Files.delete(domain);
            Path absent = domain.resolveSibling("absent-target");
            Files.createSymbolicLink(domain, absent.getFileName());
            check(!GuestPreferenceDefaults.install(root.toFile()) && Files.isSymbolicLink(domain) && !Files.exists(absent),
                    "dangling guest symlink remains untouched");
            Files.delete(domain);
            Files.createDirectory(domain);
            check(!GuestPreferenceDefaults.install(root.toFile()) && Files.isDirectory(domain),
                    "existing directory remains untouched");
            Files.delete(domain);
            ExecutorService pool = Executors.newFixedThreadPool(8);
            try {
                List<Callable<Boolean>> calls = new ArrayList<>();
                for (int i = 0; i < 16; i++) calls.add(() -> GuestPreferenceDefaults.install(root.toFile()));
                int installed = 0;
                for (Future<Boolean> result : pool.invokeAll(calls)) if (result.get()) installed++;
                check(installed == 1 && Arrays.equals(initial, Files.readAllBytes(domain)),
                        "concurrent publishers install exactly one complete domain");
            } finally { pool.shutdownNow(); }
            try (java.util.stream.Stream<Path> files = Files.list(domain.getParent())) {
                check(files.noneMatch(p -> p.getFileName().toString().startsWith(".idroid-offline-")),
                        "temporary files cleaned");
            }
            System.out.println("GuestPreferenceDefaultsTest: PASS");
        } finally {
            try (java.util.stream.Stream<Path> paths = Files.walk(root)) {
                paths.sorted(java.util.Comparator.reverseOrder()).forEach(path -> {
                    try { Files.delete(path); } catch (java.io.IOException e) { throw new RuntimeException(e); }
                });
            }
        }
    }
}
