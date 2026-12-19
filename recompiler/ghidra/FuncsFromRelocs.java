// Splat2nRecomp: create functions at every R_AARCH64_RELATIVE target that lands in .text outside known functions
// (vtable slots, callbacks, function-pointer tables), then run analysis on the changes. Headless post-script.
// SPDX-License-Identifier: GPL-3.0-or-later
// Reads DT_RELA/DT_RELASZ straight from the PT_DYNAMIC block (nso2elf ELFs have no .rela.dyn section).
// Args: [out tsv of created entries]
//@category Splat2nRecomp
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.mem.Memory;
import ghidra.program.model.mem.MemoryBlock;
import java.io.PrintWriter;
import java.util.*;

public class FuncsFromRelocs extends GhidraScript {
    @Override
    public void run() throws Exception {
        Memory mem = currentProgram.getMemory();
        long base = currentProgram.getImageBase().getOffset();
        MemoryBlock dynb = mem.getBlock(".dynamic"), tb = mem.getBlock(".text");
        long dyn = dynb.getStart().getOffset();
        Map<Long, Long> tags = new HashMap<>();
        for (long p = dyn; ; p += 16) {
            long t = mem.getLong(toAddr(p)), v = mem.getLong(toAddr(p + 8));
            if (t == 0) break; tags.putIfAbsent(t, v);
        }
        long rela = base + tags.get(7L), relasz = tags.get(8L);
        byte[] rb = new byte[(int) relasz];
        mem.getBytes(toAddr(rela), rb);
        java.nio.ByteBuffer bb = java.nio.ByteBuffer.wrap(rb).order(java.nio.ByteOrder.LITTLE_ENDIAN);
        long ts = tb.getStart().getOffset(), te = tb.getEnd().getOffset();
        TreeSet<Long> targets = new TreeSet<>();
        for (int i = 0; i + 24 <= rb.length; i += 24) {
            long info = bb.getLong(i + 8), add = bb.getLong(i + 16);
            if ((info & 0xffffffffL) != 1027) continue;  // R_AARCH64_RELATIVE
            long a = base + add;
            if (a >= ts && a <= te && (a & 3) == 0) targets.add(a);
        }
        int made = 0, skipped = 0, failed = 0;
        PrintWriter w = getScriptArgs().length > 0 ? new PrintWriter(getScriptArgs()[0], "UTF-8") : null;
        monitor.initialize(targets.size());
        for (long a : targets) {
            if (monitor.isCancelled()) break;
            monitor.incrementProgress(1);
            Address ad = toAddr(a);
            if (getFunctionAt(ad) != null || getFunctionContaining(ad) != null) { skipped++; continue; }
            if (getInstructionAt(ad) == null && !disassemble(ad)) { failed++; continue; }
            Function f = createFunction(ad, null);
            if (f == null) { failed++; continue; }
            made++;
            if (w != null) w.printf("%X%n", a);
        }
        if (w != null) w.close();
        println("FuncsFromRelocs: " + targets.size() + " RELATIVE targets in .text, " + made + " functions created, " + skipped
                + " already covered, " + failed + " failed; running analysis on changes...");
        analyzeChanges(currentProgram);
        println("FuncsFromRelocs: analysis done, " + currentProgram.getFunctionManager().getFunctionCount() + " functions now");
    }
}
