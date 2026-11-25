// Splat2PC: first-pass subsystem map from the call graph. Headless post-script (run with -noanalysis on an analysed program).
// SPDX-License-Identifier: GPL-3.0-or-later
// Args: <out dir> [keyword,keyword,...]
// Writes <out>/map_import_callers.tsv  (namespace, import, caller entry, caller name)
//        <out>/map_owners.tsv          (function, #distinct import namespaces, namespaces) -- per function
//        <out>/map_strings.tsv         (keyword, string address, string, referencing function)
// and prints a short summary to the script log.
//@category Splat2PC
import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.Reference;
import java.io.PrintWriter;
import java.util.*;

public class SubsystemMap extends GhidraScript {
    static String nsOf(String full) {
        while (full.startsWith("<EXTERNAL>::")) full = full.substring(12);
        if (full.startsWith("_ZN")) {  // still mangled: read the first two nested names
            StringBuilder ns = new StringBuilder(); int i = 3, parts = 0;
            while (i < full.length() && (full.charAt(i) == 'K' || full.charAt(i) == 'V')) i++;
            while (parts < 2 && i < full.length() && Character.isDigit(full.charAt(i))) {
                int j = i; while (j < full.length() && Character.isDigit(full.charAt(j))) j++;
                int len = Integer.parseInt(full.substring(i, j));
                if (j + len > full.length()) break;
                if (parts++ > 0) ns.append("::");
                ns.append(full, j, j + len); i = j + len;
            }
            return parts == 0 ? "libc/other" : ns.toString();
        }
        String[] p = full.split("::");
        if (p.length >= 3) return p[0] + "::" + p[1];
        if (p.length == 2) return p[0];
        if (full.startsWith("nvn")) return "nvn";
        return "libc/other";
    }

    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        String out = args[0];
        String[] keys = (args.length > 1 ? args[1] : "Lp::,Cmn::,Game::,sead::,agl::,Scene,Player,Camera,Save,.byml,.szs,.bfres,.bprm,Npad,Gyro")
                .split(",");
        FunctionManager fm = currentProgram.getFunctionManager();
        Map<String, Integer> importsPerNs = new TreeMap<>(), callersPerNs = new TreeMap<>();
        Map<Function, Set<String>> owner = new HashMap<>();
        try (PrintWriter w = new PrintWriter(out + "/map_import_callers.tsv", "UTF-8")) {
            w.println("#namespace\timport\tcaller_entry\tcaller");
            for (Function f : fm.getFunctions(true)) {
                if (monitor.isCancelled()) return;
                if (!f.isThunk()) continue;
                Function t = f.getThunkedFunction(true);
                if (t == null || !t.isExternal()) continue;
                String name = t.getName(true), ns = nsOf(name);
                importsPerNs.merge(ns, 1, Integer::sum);
                for (Function c : f.getCallingFunctions(monitor)) {
                    if (c.isThunk()) continue;
                    w.printf("%s\t%s\t%X\t%s%n", ns, name, c.getEntryPoint().getOffset(), c.getName(true));
                    callersPerNs.merge(ns, 1, Integer::sum);
                    owner.computeIfAbsent(c, k -> new TreeSet<>()).add(ns);
                }
            }
        }
        List<Map.Entry<Function, Set<String>>> own = new ArrayList<>(owner.entrySet());
        own.sort((a, b) -> b.getValue().size() - a.getValue().size());
        try (PrintWriter w = new PrintWriter(out + "/map_owners.tsv", "UTF-8")) {
            w.println("#entry\tfunction\tn_namespaces\tnamespaces");
            for (var e : own)
                w.printf("%X\t%s\t%d\t%s%n", e.getKey().getEntryPoint().getOffset(), e.getKey().getName(true), e.getValue().size(),
                        String.join(",", e.getValue()));
        }
        Map<String, Integer> strHits = new LinkedHashMap<>();
        for (String k : keys) strHits.put(k, 0);
        try (PrintWriter w = new PrintWriter(out + "/map_strings.tsv", "UTF-8")) {
            w.println("#keyword\tstring_addr\tstring\tref_function_entry\tref_function");
            DataIterator it = currentProgram.getListing().getDefinedData(true);
            while (it.hasNext() && !monitor.isCancelled()) {
                Data d = it.next();
                if (!d.hasStringValue()) continue;
                String s = String.valueOf(d.getValue());
                for (String k : keys) {
                    if (!s.contains(k)) continue;
                    strHits.merge(k, 1, Integer::sum);
                    boolean any = false;
                    for (Reference r : getReferencesTo(d.getAddress())) {
                        Function c = fm.getFunctionContaining(r.getFromAddress());
                        if (c == null) continue;
                        any = true;
                        w.printf("%s\t%X\t%s\t%X\t%s%n", k, d.getAddress().getOffset(), s.replace('\t', ' ').replace('\n', ' '),
                                c.getEntryPoint().getOffset(), c.getName(true));
                    }
                    if (!any) w.printf("%s\t%X\t%s\t\t%n", k, d.getAddress().getOffset(), s.replace('\t', ' ').replace('\n', ' '));
                }
            }
        }
        StringBuilder sb = new StringBuilder("SubsystemMap: imports/callers per namespace:");
        importsPerNs.entrySet().stream().sorted((a, b) -> callersPerNs.getOrDefault(b.getKey(), 0) - callersPerNs.getOrDefault(a.getKey(), 0))
                .limit(14).forEach(e -> sb.append(" ").append(e.getKey()).append("=").append(e.getValue()).append("/")
                        .append(callersPerNs.getOrDefault(e.getKey(), 0)));
        println(sb.toString());
        println("SubsystemMap: " + owner.size() + " functions call imports; top multi-namespace callers: " +
                own.stream().limit(5).map(e -> e.getKey().getName() + "(" + e.getValue().size() + ")").reduce((a, b) -> a + ", " + b).orElse("-"));
        println("SubsystemMap: string hits " + strHits);
    }
}
