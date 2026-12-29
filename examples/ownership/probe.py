"""Run a manually reference-counted closure across the host C ABI."""
import ctypes as c
import os

windows = os.name == 'nt'
runtime = c.CDLL('msvcrt.dll' if windows else None)
runtime.malloc.argtypes = [c.c_size_t]
runtime.malloc.restype = c.c_void_p
runtime.free.argtypes = [c.c_void_p]
runtime.free.restype = None
allocate_type = c.CFUNCTYPE(c.c_void_p, c.c_size_t)
release_type = c.CFUNCTYPE(None, c.c_void_p)


class Box(c.Structure):
    _fields_ = [('refs', c.c_int32), ('value', c.c_int32), ('dispose', c.c_void_p)]


def check(path):
    function = c.CDLL(str(path)).probe
    function.argtypes = [allocate_type, release_type, c.c_int32, c.c_int32, c.c_int32]
    function.restype = c.c_int32
    live = {}
    errors = []
    attempts = allocations = drops = 0

    @allocate_type
    def allocate(size):
        nonlocal attempts, allocations
        attempts += 1
        if size != c.sizeof(Box):
            errors.append(('unexpected layout', size))
            return None
        if fail:
            return None
        address = runtime.malloc(size)
        if address:
            live[address] = initial
            allocations += 1
        return address

    @release_type
    def dispose(address):
        nonlocal drops
        if address not in live:
            errors.append(('unexpected destructor call', address))
            return
        box = Box.from_address(address)
        if box.refs != 0 or box.value != live[address] or box.dispose != c.cast(dispose, c.c_void_p).value:
            errors.append(('wrong object state', box.refs, box.value))
        del live[address]
        drops += 1
        runtime.free(address)

    for index in range(12000):
        initial = c.c_int32(index * 98765431 + 32).value
        operand = c.c_int32(index * -4567 + 10).value
        fail = index % 3 == 2
        early = index % 3 == 1
        result = function(allocate, dispose, initial, operand, int(early))
        expected = -1 if fail else -2 if early else c.c_int32(initial + operand).value
        assert result == expected, (index, result, expected)
        assert not errors and not live, (index, errors, live)
        assert attempts == index + 1 and allocations == drops
    assert (attempts, allocations, drops) == (12000, 8000, 8000)
    print(f'{path.name}   {attempts} calls   {allocations} allocations   {drops} destructions   {len(live)} live')
