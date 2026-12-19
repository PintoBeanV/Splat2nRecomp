// SPDX-License-Identifier: GPL-3.0-or-later
// Ghidra headless post-script: for each given string, find every place it is stored (null-terminated, any memory block)
// and list the functions that reference it (direct references from Ghidra's analysis).
// Args: <out file> <string> [<string> ...]. Output: one line per (string, address, function entry, function name, ref addr).
//@category Splat2nRecomp
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.mem.Memory;
import ghidra.program.model.mem.MemoryBlock;
import ghidra.program.model.symbol.Reference;
import java.io.PrintWriter;
import java.nio.charset.StandardCharsets;

public class XrefStrings extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        if (args.length < 2) { println("XrefStrings: usage <out> <string>..."); return; }
        Memory mem = currentProgram.getMemory();
        int nlines = 0;
        try (PrintWriter out = new PrintWriter(args[0], "UTF-8")) {
            out.println("#string\tstring_addr\tfunc_entry\tfunc_name\tref_from");
            for (int i = 1; i < args.length; i++) {
                byte[] pat = (args[i] + "\0").getBytes(StandardCharsets.US_ASCII);
                for (MemoryBlock b : mem.getBlocks()) {
                    if (!b.isInitialized()) continue;
                    Address a = b.getStart();
                    while (a != null && a.compareTo(b.getEnd()) <= 0) {
                        Address hit = mem.findBytes(a, b.getEnd(), pat, null, true, monitor);
                        if (hit == null) break;
                        // only whole strings: the byte before is 0 (or the block start)
                        boolean whole = true;
                        try { if (hit.compareTo(b.getStart()) > 0 && mem.getByte(hit.subtract(1)) != 0) whole = false; } catch (Exception e) { }
                        if (whole) {
                            Reference[] refs = getReferencesTo(hit);
                            if (refs.length == 0) { out.println(args[i] + "\t" + hit + "\t-\t(no references)\t-"); nlines++; }
                            for (Reference r : refs) {
                                Function f = getFunctionContaining(r.getFromAddress());
                                out.println(args[i] + "\t" + hit + "\t" + (f != null ? f.getEntryPoint() : "-") + "\t" + (f != null ? f.getName() : "-") + "\t" + r.getFromAddress());
                                nlines++;
                            }
                        }
                        a = hit.add(1);
                    }
                }
            }
        }
        println("XrefStrings: " + nlines + " lines written to " + args[0]);
    }
}
