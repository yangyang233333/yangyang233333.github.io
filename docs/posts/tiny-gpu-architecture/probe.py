"""Run after make compile in tiny-gpu 02b6c2c, with cocotb 1.9.2 and Icarus 11."""

import ast
import os
from pathlib import Path
import subprocess
import xml.etree.ElementTree as ET

import cocotb
from cocotb.triggers import ReadOnly, RisingEdge


def kernel(name):
    if name == "tail":
        return [0x902A, 0xF000], [], 3
    if name == "branch":
        return [0x9201, 0x20F2, 0x1804, 0x912A, 0xF000], [], 4
    if name == "blocks":
        return [0x50DE, 0x300F, 0x8000, 0xF000], [], 12

    # Read the original test vectors without registering its test a second time.
    original = "matadd" if name == "partial" else name
    tree = ast.parse(Path(f"test/test_{original}.py").read_text())
    fields = {}
    for node in ast.walk(tree):
        if isinstance(node, ast.Assign) and isinstance(node.targets[0], ast.Name):
            key = node.targets[0].id
            if key in ("program", "data", "threads"):
                fields[key] = ast.literal_eval(node.value)
    return fields["program"], fields["data"], 6 if name == "partial" else fields["threads"]


@cocotb.test()
async def measure(dut):
    from test.helpers.memory import Memory
    from test.helpers.setup import setup

    case = os.environ["PROBE_CASE"]
    program, data, count = kernel(case)
    fetch_width = len(dut.program_mem_read_valid)
    data_width = len(dut.data_mem_read_valid)
    code = Memory(dut, 8, 16, fetch_width, "program")
    ram = Memory(dut, 8, 8, data_width, "data")
    await setup(dut, code, program, ram, data, count)

    cycles = 0
    waits = [[0, 0, 0], [0, 0, 0]]
    seen = set()
    # Match the upstream loop's sampling point, but cap non-terminating runs.
    while dut.done.value != 1 and cycles < 1000:
        ram.run()
        code.run()
        await ReadOnly()
        for index in range(2):
            core = dut.cores[index].core_instance
            state = int(core.core_state.value)
            address = int(core.current_pc.value)
            if state == 4 and address in (6, 8, 11):
                waits[index][(6, 8, 11).index(address)] += 1
            if state == 6 and (index, int(core.block_id.value), address) not in seen:
                seen.add((index, int(core.block_id.value), address))
                if case in ("tail", "branch", "blocks", "partial"):
                    lanes = [core.threads[slot].pc_instance for slot in range(4)]
                    print("UPDATE", cycles, index, int(core.block_id.value), address,
                          "next", [int(lane.next_pc.value) for lane in lanes],
                          "NZP", [str(lane.nzp.value) for lane in lanes])
        await RisingEdge(dut.clk)
        cycles += 1

    print("RESULT", case, fetch_width, data_width, cycles, "done", int(dut.done.value),
          "waits", waits, "memory", ram.memory[:24], flush=True)
    if case in ("matadd", "matmul", "blocks", "branch"):
        assert dut.done.value == 1
    if case == "matadd":
        assert ram.memory[16:24] == list(range(0, 16, 2))
    if case == "matmul":
        assert ram.memory[8:12] == [7, 10, 15, 22]
    if case == "blocks":
        assert ram.memory[:12] == list(range(12))
    if case == "partial" and dut.done.value == 1:
        assert ram.memory[16:22] == list(range(0, 12, 2))


def run():
    def config(option):
        return subprocess.check_output(["cocotb-config", option], text=True).strip()

    results = Path("build/probe-results.xml")
    simulator = "build/probe.vvp"
    env = dict(os.environ, MODULE=Path(__file__).stem, LIBPYTHON_LOC=config("--libpython"),
               PYTHONPATH=os.pathsep.join([str(Path.cwd()), str(Path(__file__).resolve().parent)]),
               COCOTB_RESULTS_FILE=str(results), COCOTB_LOG_LEVEL="WARNING")
    library = Path(config("--prefix")) / "cocotb/libs"
    for fetch_width in (1, 2):
        for data_width in (1, 2, 4, 8):
            subprocess.run(["iverilog", "-g2012", "-s", "gpu", "-o", simulator,
                            f"-Pgpu.PROGRAM_MEM_NUM_CHANNELS={fetch_width}",
                            f"-Pgpu.DATA_MEM_NUM_CHANNELS={data_width}", "build/gpu.v"], check=True)
            cases = ["matadd"]
            if (fetch_width, data_width) == (1, 4):
                cases.extend(["matmul", "tail", "partial", "branch", "blocks"])
            for case in cases:
                results.unlink(missing_ok=True)
                subprocess.run(["vvp", "-M", str(library), "-m", "libcocotbvpi_icarus", simulator],
                               env=dict(env, PROBE_CASE=case), check=True, timeout=60)
                tests = ET.parse(results).findall(".//testcase")
                if len(tests) != 1 or len(tests[0]):
                    raise RuntimeError(f"Check {case}: {results}")


if __name__ == "__main__":
    run()
