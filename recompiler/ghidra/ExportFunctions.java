// Splat2nRecomp: export the function list as TSV: entry, size, name, source, thunk, callers, callees. Headless post-script.
// SPDX-License-Identifier: GPL-3.0-or-later
// Args: <out tsv path>. Prints one summary line to the script log.
//@category Splat2nRecomp
import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.SourceType;
import java.io.PrintWriter;
import java.util.EnumMap;

public class ExportFunctions extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        if (args.length < 1) { printerr("usage: ExportFunctions.java <out.tsv>"); return; }
        int n = 0, thunks = 0; long bytes = 0;
        EnumMap<SourceType, Integer> bySrc = new EnumMap<>(SourceType.class);
        try (PrintWriter w = new PrintWriter(args[0], "UTF-8")) {
            w.println("#entry\tsize\tname\tsource\tthunk\tcallers\tcallees");
            for (Function f : currentProgram.getFunctionManager().getFunctions(true)) {
                if (monitor.isCancelled()) break;
                long size = f.getBody().getNumAddresses();
                SourceType src = f.getSymbol().getSource();
                bySrc.merge(src, 1, Integer::sum);
                if (f.isThunk()) thunks++;
                w.printf("%X\t%d\t%s\t%s\t%d\t%d\t%d%n", f.getEntryPoint().getOffset(), size, f.getName(true), src,
                        f.isThunk() ? 1 : 0, f.getCallingFunctions(monitor).size(), f.getCalledFunctions(monitor).size());
                n++; bytes += size;
            }
        }
        println("ExportFunctions: " + n + " functions (" + thunks + " thunks, " + bytes + " bytes) by name source " + bySrc + " -> " + args[0]);
    }
}
