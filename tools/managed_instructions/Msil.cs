using System;
using System.Collections.Generic;
using System.Reflection;
using System.Reflection.Emit;
using System.Reflection.Metadata;

var missing = new HashSet<ILOpCode>(Enum.GetValues<ILOpCode>());
foreach (var field in typeof(OpCodes).GetFields(BindingFlags.Public | BindingFlags.Static)) {
    if (field.GetValue(null) is OpCode op) {
        if (op.OpCodeType != OpCodeType.Nternal && !missing.Remove((ILOpCode)(ushort)op.Value)) {
            throw new InvalidOperationException($"Unexpected opcode {op.Name}");
        }
        Console.WriteLine($"{op.Name}\t{(ushort)op.Value:X2}\t{op.OperandType}\t{op.OpCodeType}\t{op.FlowControl}\t{op.StackBehaviourPop}\t{op.StackBehaviourPush}");
    }
}
if (missing.Count != 0) throw new InvalidOperationException($"Missing {string.Join(", ", missing)}");
