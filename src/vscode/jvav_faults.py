"""Let the native Jvav handler inspect faults at compiler-listed instructions."""

import struct

import lldb

_installed_target = None


def _fault_sites(target, image):
    # fault_access.cpp emits four instruction offsets followed by the recovery
    # return. The read and write leaves each have a private scratch operand.
    sites = {}
    for stem, indices in (("__jvav_fault", (0, 1, 2, 3)),
                          ("__jvav_fault_read", (0, 2)),
                          ("__jvav_fault_write", (1, 3))):
        leaf = image.FindSymbol(stem + "_bytes").GetStartAddress()
        table = image.FindSymbol(stem + "_sites").GetStartAddress()
        if not leaf.IsValid() or not table.IsValid() or leaf.GetSection() != table.GetSection():
            continue
        error = lldb.SBError()
        data = target.ReadMemory(table, 20, error)
        if error.Fail() or not data or len(data) != 20:
            continue
        load, store, load_byte, store_byte, resume = offsets = struct.unpack("<5I", data)
        base = leaf.GetFileAddress()
        if not (0 < load < store < load_byte < store_byte < resume < table.GetFileAddress() - base):
            continue
        for index in indices:
            sites[base + offsets[index]] = stem != "__jvav_fault"
    return sites


class ProtectedAccess:
    def __init__(self, target, extra_args, internal_dict=None):
        self.image = target.FindModule(target.GetExecutable())
        self.sites = _fault_sites(target, self.image)

    def handle_stop(self, exe_ctx, stream):
        thread = exe_ctx.GetThread()
        if not thread.IsValid() or thread.GetStopReason() != lldb.eStopReasonSignal or not thread.GetStopReasonDataCount():
            return True
        pc = thread.GetFrameAtIndex(0).GetPCAddress()
        if not pc.IsValid() or pc.GetModule() != self.image:
            return True
        direct = self.sites.get(pc.GetFileAddress())
        if direct is None:
            return True
        signals = exe_ctx.GetProcess().GetUnixSignals()
        number = thread.GetStopReasonDataAtIndex(0)
        if number == signals.GetSignalNumberFromName("SIGBUS"):
            return False
        # Only direct accesses recover segmentation faults. The native handler
        # checks the address and hardware cause and re-delivers rejected signals.
        return not (direct and number == signals.GetSignalNumberFromName("SIGSEGV"))


def __lldb_init_module(debugger, internal_dict):
    global _installed_target
    target = debugger.GetSelectedTarget()
    if not target.IsValid() or (_installed_target is not None and target == _installed_target):
        return
    image = target.FindModule(target.GetExecutable())
    if not image.IsValid() or not _fault_sites(target, image):
        return

    def command(text):
        result = lldb.SBCommandReturnObject()
        debugger.GetCommandInterpreter().HandleCommand(text, result)
        if not result.Succeeded():
            print("Jvav: " + result.GetError())
        return result.Succeeded()

    # A stop hook votes per thread. A simultaneous user breakpoint still wins.
    if not command("target stop-hook add -P jvav_faults.ProtectedAccess"):
        return
    if not command("process handle --stop true --pass true SIGBUS SIGSEGV"):
        return
    if "-apple-" in target.GetTriple():
        # Let Darwin produce a BSD signal instead of repeatedly retrying the
        # Mach exception. Keep all other signal stops and debugger settings.
        key = "platform.plugin.darwin.ignored-exceptions"
        instance = debugger.GetInstanceName()
        current = (debugger.GetInternalVariableValue(key, instance).GetStringAtIndex(0) or "").strip('"')
        if "EXC_BAD_ACCESS" not in current.split("|"):
            value = current + "|EXC_BAD_ACCESS" if current else "EXC_BAD_ACCESS"
            error = debugger.SetInternalVariable(key, value, instance)
            if error.Fail():
                print("Jvav: " + error.GetCString())
                return
    _installed_target = target
