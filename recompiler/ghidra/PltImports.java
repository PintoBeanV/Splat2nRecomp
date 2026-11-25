// Splat2PC: re-link AArch64 PLT stubs to the right imports for an nso2elf ELF (it has no .plt/.rela.plt sections,
// so Ghidra's thunk analysis points every stub at one placeholder). Headless post-script; modifies the program.
// SPDX-License-Identifier: GPL-3.0-or-later
// How: read DT_JMPREL/DT_PLTRELSZ/DT_SYMTAB/DT_STRTAB from the PT_DYNAMIC block, map GOT slot -> symbol name; then for
// every function whose code is `adrp x16,P; ldr x17,[x16,#o]; add x16,x16,#o; br x17` look up GOT=P+o and re-thunk it
// to the external location whose original imported name is that symbol (or name it, if none).
// Args: <out tsv>  (plt address, got address, symbol, linked external)
//@category Splat2PC
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.mem.Memory;
import ghidra.program.model.mem.MemoryBlock;
import ghidra.program.model.symbol.*;
import java.io.PrintWriter;
import java.util.*;

public class PltImports extends GhidraScript {
    Memory mem; long base;
    Address A(long imageOff) { return toAddr(base + imageOff); }
    long q(long imageOff) throws Exception { return mem.getLong(A(imageOff)); }

    @Override
    public void run() throws Exception {
        mem = currentProgram.getMemory(); base = currentProgram.getImageBase().getOffset();
        MemoryBlock dynb = mem.getBlock(".dynamic");
        if (dynb == null) { printerr("PltImports: no .dynamic block"); return; }
        long dyn = dynb.getStart().getOffset() - base;
        Map<Long, Long> tags = new HashMap<>();
        for (long p = dyn; ; p += 16) { long t = q(p), v = q(p + 8); if (t == 0) break; tags.putIfAbsent(t, v); }
        long jmprel = tags.getOrDefault(23L, 0L), pltsz = tags.getOrDefault(2L, 0L), symtab = tags.get(6L), strtab = tags.get(5L);
        Map<Long, String> gotToSym = new HashMap<>();
        for (long r = jmprel; r < jmprel + pltsz; r += 24) {
            long off = q(r), info = q(r + 8);
            int sym = (int) (info >>> 32);
            long nameOff = mem.getInt(A(symtab + 24L * sym)) & 0xffffffffL;
            StringBuilder sb = new StringBuilder();
            for (long c = strtab + nameOff; ; c++) { byte b = mem.getByte(A(c)); if (b == 0) break; sb.append((char) b); }
            gotToSym.put(base + off, sb.toString());
        }
        // original imported (mangled) name -> external location
        ExternalManager em = currentProgram.getExternalManager();
        Map<String, ExternalLocation> ext = new HashMap<>();
        for (String lib : em.getExternalLibraryNames()) {
            ExternalLocationIterator it = em.getExternalLocations(lib);
            while (it.hasNext()) {
                ExternalLocation l = it.next();
                String o = l.getOriginalImportedName();
                ext.put(o != null ? o : l.getLabel(), l);
                ext.putIfAbsent(l.getLabel(), l);
            }
        }
        int stubs = 0, linked = 0, named = 0;
        try (PrintWriter w = new PrintWriter(getScriptArgs()[0], "UTF-8")) {
            w.println("#plt\tgot\tsymbol\tlinked_external");
            for (Function f : currentProgram.getFunctionManager().getFunctions(true)) {
                Address e = f.getEntryPoint();
                int i0, i1, i3;
                try { i0 = mem.getInt(e); i1 = mem.getInt(e.add(4)); i3 = mem.getInt(e.add(12)); } catch (Exception ex) { continue; }
                if ((i0 & 0x9F00001F) != 0x90000010 || (i1 & 0xFFC003FF) != 0xF9400211 || i3 != 0xD61F0220) continue;
                long imm = (((long) (i0 >>> 5) & 0x7FFFF) << 2) | ((i0 >>> 29) & 3);
                if ((imm & (1L << 20)) != 0) imm -= (1L << 21);
                long page = (e.getOffset() & ~0xFFFL) + (imm << 12);
                long got = page + (((i1 >>> 10) & 0xFFF) * 8L);
                String sym = gotToSym.get(got);
                if (sym == null) continue;
                stubs++;
                ExternalLocation l = ext.get(sym);
                Function ef = l != null ? l.getFunction() : null;
                if (ef == null && l != null) ef = l.createFunction();
                if (ef != null) { f.setThunkedFunction(ef); linked++; }
                else { f.setThunkedFunction(null); f.setName(sym, SourceType.IMPORTED); named++; }
                w.printf("%X\t%X\t%s\t%s%n", e.getOffset(), got, sym, ef != null ? ef.getName(true) : "-");
            }
        }
        println("PltImports: " + gotToSym.size() + " JMPREL slots, " + stubs + " PLT stubs found, " + linked + " linked to externals, " + named + " named only");
    }
}
