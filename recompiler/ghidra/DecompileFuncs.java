// SPDX-License-Identifier: GPL-3.0-or-later
// Splat2nRecomp: decompile the functions at the given addresses to one C file each (game-agnostic).
// Args: <out dir> <hex address> [<hex address> ...]
//@category Splat2nRecomp
import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import java.io.File;
import java.io.PrintWriter;

public class DecompileFuncs extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] a = getScriptArgs();
        File out = new File(a[0]); out.mkdirs();
        DecompInterface d = new DecompInterface();
        d.openProgram(currentProgram);
        int ok = 0;
        for (int i = 1; i < a.length; i++) {
            Address at = currentProgram.getAddressFactory().getDefaultAddressSpace().getAddress(Long.parseUnsignedLong(a[i].replace("0x", ""), 16));
            Function f = getFunctionContaining(at);
            if (f == null) { println("DecompileFuncs: no function at " + a[i]); continue; }
            DecompileResults r = d.decompileFunction(f, 120, monitor);
            if (r == null || !r.decompileCompleted()) { println("DecompileFuncs: FAILED " + f.getName()); continue; }
            try (PrintWriter w = new PrintWriter(new File(out, f.getEntryPoint().toString() + ".c"), "UTF-8")) {
                w.print(r.getDecompiledFunction().getC());
            }
            ok++;
        }
        d.dispose();
        println("DecompileFuncs: " + ok + " of " + (a.length - 1) + " functions written to " + out);
    }
}
