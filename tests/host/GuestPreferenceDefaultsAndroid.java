package dev.idroid.panel;

import java.io.File;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;

/** Android diagnostic entry point; runs only when explicitly invoked via dalvikvm. */
public final class GuestPreferenceDefaultsAndroid {
    public static void main(String[] args) {
        if (args.length != 1) {
            System.out.println("usage: GuestPreferenceDefaultsAndroid ROOT");
            System.exit(2);
        }
        File root = new File(args[0]);
        Path domain = new File(root, GuestPreferenceDefaults.OFFLINE_DOMAIN).toPath();
        System.out.println("java=" + System.getProperty("java.version")
                + " vm=" + System.getProperty("java.vm.name"));
        System.out.println("root=" + root + " domainExists="
                + Files.exists(domain, LinkOption.NOFOLLOW_LINKS));
        try {
            boolean installed = GuestPreferenceDefaults.install(root);
            System.out.println("installed=" + installed + " domainExists="
                    + Files.exists(domain, LinkOption.NOFOLLOW_LINKS)
                    + " bytes=" + Files.size(domain));
            System.out.println("GuestPreferenceDefaultsAndroid: PASS");
        } catch (Throwable failure) {
            System.out.println("GuestPreferenceDefaultsAndroid: FAILED");
            failure.printStackTrace(System.out);
            System.exit(1);
        }
    }
}
