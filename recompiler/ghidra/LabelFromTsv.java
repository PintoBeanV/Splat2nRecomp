// Splat2nRecomp: apply labels + comments from a TSV (hex address <tab> label <tab> comment). Headless post-script.
// SPDX-License-Identifier: GPL-3.0-or-later
// Args: <tsv path>. Labels are added as USER_DEFINED and made primary only where the current name is a default one.
//@category Splat2nRecomp
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.CodeUnit;
import ghidra.program.model.symbol.*;
import java.nio.file.*;
import java.util.List;

public class LabelFromTsv extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        if (args.length < 1) { printerr("usage: LabelFromTsv.java <tsv>"); return; }
        List<String> lines = Files.readAllLines(Paths.get(args[0]));
        SymbolTable st = currentProgram.getSymbolTable();
        int ok = 0, bad = 0;
        for (String line : lines) {
            if (line.isBlank() || line.startsWith("#")) continue;
            String[] f = line.split("\t", 3);
            try {
                Address a = currentProgram.getAddressFactory().getDefaultAddressSpace().getAddress(Long.parseUnsignedLong(f[0], 16));
                if (!currentProgram.getMemory().contains(a)) { bad++; continue; }
                Symbol s = st.createLabel(a, f[1], SourceType.USER_DEFINED);
                Symbol prim = st.getPrimarySymbol(a);
                if (prim != null && prim != s && prim.getSource() == SourceType.DEFAULT) s.setPrimary();
                if (f.length > 2) {
                    CodeUnit cu = currentProgram.getListing().getCodeUnitContaining(a);
                    if (cu != null) {
                        String old = cu.getComment(CodeUnit.EOL_COMMENT);
                        cu.setComment(CodeUnit.EOL_COMMENT, old == null ? f[2] : old + " | " + f[2]);
                    }
                }
                ok++;
            } catch (Exception e) { bad++; }
        }
        println("LabelFromTsv: " + ok + " labels applied, " + bad + " skipped from " + args[0]);
    }
}
