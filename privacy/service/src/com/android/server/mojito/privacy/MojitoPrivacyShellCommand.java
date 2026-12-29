// SPDX-License-Identifier: Apache-2.0
package com.android.server.mojito.privacy;

import android.os.ShellCommand;

import java.io.PrintWriter;

/**
 * Shell CLI handler for {@code cmd mojito_app_environment}.
 */
final class MojitoPrivacyShellCommand extends ShellCommand {
    private final MojitoPrivacyService mService;

    MojitoPrivacyShellCommand(MojitoPrivacyService service) {
        mService = service;
    }

    @Override
    public int onCommand(String cmd) {
        if (cmd == null) {
            return handleDefaultCommands(null);
        }
        final PrintWriter pw = getOutPrintWriter();
        final PrintWriter err = getErrPrintWriter();
        try {
            switch (cmd) {
                case "status":
                    pw.println(mService.getStatusJsonInternal());
                    return 0;
                case "resources":
                    for (String r : mService.listResourcesInternal()) {
                        pw.println(r);
                    }
                    return 0;
                case "templates":
                    for (String t : mService.listTemplatesInternal()) {
                        pw.println(t);
                    }
                    return 0;
                case "get": {
                    int userId = parseUserFlagOrDefault();
                    String pkg = getNextArgRequired();
                    pw.println(mService.getPackagePolicyJsonInternal(userId, pkg));
                    return 0;
                }
                case "set": {
                    int userId = parseUserFlagOrDefault();
                    String pkg = getNextArgRequired();
                    String resource = getNextArgRequired();
                    String op = getNextArgRequired();
                    String action = getNextArgRequired();
                    String lifetime = getNextArg();
                    if (lifetime == null) {
                        lifetime = "ALWAYS";
                    }
                    boolean ok = mService.setRuleInternal(userId, pkg, resource, op, action, lifetime);
                    pw.println(ok ? "OK" : "FAILED");
                    return ok ? 0 : 1;
                }
                case "template": {
                    int userId = parseUserFlagOrDefault();
                    String pkg = getNextArgRequired();
                    String templateId = getNextArgRequired();
                    String mode = getNextArg();
                    if (mode == null) {
                        mode = "REPLACE";
                    }
                    boolean ok = mService.applyTemplateInternal(userId, pkg, templateId, mode);
                    pw.println(ok ? "OK" : "FAILED");
                    return ok ? 0 : 1;
                }
                case "reset": {
                    int userId = parseUserFlagOrDefault();
                    String pkg = getNextArgRequired();
                    boolean ok = mService.resetPackageInternal(userId, pkg);
                    pw.println(ok ? "OK" : "FAILED");
                    return ok ? 0 : 1;
                }
                case "audit": {
                    String maxStr = getNextArg();
                    int max = maxStr == null ? 50 : Integer.parseInt(maxStr);
                    pw.println(mService.getAuditLogJsonInternal(max));
                    return 0;
                }
                default:
                    return handleDefaultCommands(cmd);
            }
        } catch (IllegalArgumentException | SecurityException e) {
            err.println("Error: " + e.getMessage());
            return 1;
        }
    }

    private int parseUserFlagOrDefault() {
        String opt = getNextOption();
        if (opt == null) {
            return 0;
        }
        if ("--user".equals(opt)) {
            return Integer.parseInt(getNextArgRequired());
        }
        throw new IllegalArgumentException("Unknown option: " + opt);
    }

    private static boolean parseBoolArg(String raw) {
        return "true".equalsIgnoreCase(raw) || "1".equals(raw);
    }

    @Override
    public void onHelp() {
        final PrintWriter pw = getOutPrintWriter();
        pw.println("Mojito pure-native privacy control (cmd mojito_app_environment):");
        pw.println("  status");
        pw.println("  resources");
        pw.println("  templates");
        pw.println("  get [--user <id>] <package>");
        pw.println("  set [--user <id>] <package> <RESOURCE> <OPERATION> <ALLOW|MOCK|DENY|ASK> [ALWAYS|FOREGROUND|SESSION]");
        pw.println("  template [--user <id>] <package> <template_id> [REPLACE|MERGE]");
        pw.println("  reset [--user <id>] <package>");
        pw.println("  audit [max_entries]");
    }
}
