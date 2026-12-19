import java.lang.classfile.Opcode;
import java.util.Locale;

class Jvm {
    public static void main(String[] args) {
        for (var op : Opcode.values()) {
            System.out.printf(Locale.ROOT, "%s\t%02X\t%d\t%s%n", op.name().toLowerCase(Locale.ROOT), op.bytecode(), op.sizeIfFixed(), op.kind());
        }
    }
}
