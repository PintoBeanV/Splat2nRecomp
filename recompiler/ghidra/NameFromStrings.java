// Splat2nRecomp: name functions from strings they reference. Headless post-script; modifies the program.
// SPDX-License-Identifier: GPL-3.0-or-later
// Rules (only functions that still have a DEFAULT name are touched):
//   sig   : a __PRETTY_FUNCTION__-style signature ("void Cmn::Cloud::initialize(gsys::ModelScene *, sead::Heap *)")
//           referenced by exactly one function -> that function becomes Cmn::Cloud::initialize.
//   class : a bare qualified class name ("Cmn::SoundMgr", "sead::ResourceMgr") referenced by 1..3 functions -> each goes
//           into that namespace as ref_<addr> (it touches the class; the exact method is unknown).
// Args: <out tsv> (entry, new name, rule, evidence, refs)
//@category Splat2nRecomp
import ghidra.app.script.GhidraScript;
import ghidra.app.util.NamespaceUtils;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import java.io.PrintWriter;
import java.util.*;
import java.util.regex.*;

public class NameFromStrings extends GhidraScript {
    static final Pattern SIG = Pattern.compile(
        "^(?:(?:static|virtual)\\s+)?(?:[\\w:<>*&,\\s]+?\\s+)?((?:[A-Za-z_]\\w*::)+~?[A-Za-z_]\\w*)\\((.*)\\)(?:\\s*const)?$");
    static final Pattern CLS = Pattern.compile("^(?:[A-Za-z_]\\w*::)+[A-Za-z_]\\w*$");

    @Override
    public void run() throws Exception {
        FunctionManager fm = currentProgram.getFunctionManager();
        int sig = 0, cls = 0, ambiguous = 0, notDefault = 0, clash = 0;
        try (PrintWriter w = new PrintWriter(getScriptArgs()[0], "UTF-8")) {
            w.println("#entry\tnew_name\trule\tevidence\trefs");
            DataIterator it = currentProgram.getListing().getDefinedData(true);
            while (it.hasNext() && !monitor.isCancelled()) {
                Data d = it.next();
                if (!d.hasStringValue()) continue;
                String s = String.valueOf(d.getValue()).trim();
                Matcher m = SIG.matcher(s);
                boolean isSig = m.matches();
                boolean isCls = !isSig && CLS.matcher(s).matches() && !s.startsWith("State::");
                if (!isSig && !isCls) continue;
                Set<Function> refs = new LinkedHashSet<>();
                for (Reference r : getReferencesTo(d.getAddress())) {
                    Function f = fm.getFunctionContaining(r.getFromAddress());
                    if (f != null) refs.add(f);
                }
                if (refs.isEmpty()) continue;
                if (isSig && refs.size() != 1) { ambiguous++; continue; }
                if (isCls && refs.size() > 3) { ambiguous++; continue; }
                String qual = isSig ? m.group(1) : s;
                for (Function f : refs) {
                    if (f.getSymbol().getSource() != SourceType.DEFAULT) { notDefault++; continue; }
                    String nsPath, name;
                    if (isSig) { int k = qual.lastIndexOf("::"); nsPath = qual.substring(0, k); name = qual.substring(k + 2); }
                    else { nsPath = qual; name = String.format("ref_%x", f.getEntryPoint().getOffset()); }
                    try {
                        Namespace ns = NamespaceUtils.createNamespaceHierarchy(nsPath, currentProgram.getGlobalNamespace(), currentProgram, SourceType.ANALYSIS);
                        f.setParentNamespace(ns);
                        try { f.setName(name, SourceType.USER_DEFINED); }
                        catch (ghidra.util.exception.DuplicateNameException e) {
                            f.setName(name + String.format("_%x", f.getEntryPoint().getOffset()), SourceType.USER_DEFINED); clash++;
                        }
                    } catch (Exception e) { printerr("NameFromStrings: " + qual + ": " + e.getMessage()); continue; }
                    if (isSig) sig++; else cls++;
                    w.printf("%X\t%s\t%s\t%s\t%d%n", f.getEntryPoint().getOffset(), f.getName(true), isSig ? "sig" : "class",
                            s.replace('\t', ' '), refs.size());
                }
            }
        }
        println("NameFromStrings: " + sig + " named from signatures, " + cls + " placed by class name, " + ambiguous
                + " strings skipped (too many refs), " + notDefault + " already named, " + clash + " name clashes suffixed");
    }
}
