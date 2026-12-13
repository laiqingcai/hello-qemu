# 为 hello 模块加载符号。
#
# 内核自带的 lx-symbols 只给 .text/.data/.rodata/.bss 等 section 传地址，
# 而 hello.ko 里的 .init.text/.exit.text 等 section 在 ELF 中的 VMA 都是 0，
# 不显式传地址会让 gdb 的函数区间互相重叠（例如 PC 落在 hello_read 却
# 显示成 hello_init/hello_exit），参数也无法解析。
#
# 这个命令从内核里已加载模块的 struct module->sect_attrs 读出每个 section
# 的真实地址，再调用 add-symbol-file，一次性把所有 section 都指定好。

import gdb


class HelloSymbols(gdb.Command):
    """(Re)load symbols of the 'hello' module with all section addresses.

Usage: hello-symbols [path/to/hello.ko]
"""

    def __init__(self):
        super(HelloSymbols, self).__init__("hello-symbols",
                                           gdb.COMMAND_FILES,
                                           gdb.COMPLETE_FILENAME)

    def invoke(self, arg, from_tty):
        from linux import modules, constants

        path = arg.strip() or "/home/lqc/share/hello-qemu/hello.ko"

        for m in modules.module_list():
            if m['name'].string() != 'hello':
                continue

            try:
                sect_attrs = m['sect_attrs'].dereference()
                attrs = sect_attrs['attrs']
                nsections = int(sect_attrs['nsections'])
            except gdb.error:
                raise gdb.GdbError("hello: no section attributes")

            addrs = {}
            for n in range(nsections):
                name = attrs[n]['battr']['attr']['name'].string()
                addr = int(attrs[n]['address'])
                if addr:
                    addrs[name] = addr

            module_base = int(m['mem'][constants.LX_MOD_TEXT]['base'])
            text = addrs.pop('.text', module_base)

            flags = " ".join("-s {0} 0x{1:x}".format(k, v)
                             for k, v in addrs.items())
            cmd = "add-symbol-file {0} 0x{1:x} {2}".format(path, text, flags)
            gdb.execute("set confirm off")
            # 若之前用 lx-symbols 加载过同名文件，先删掉，避免旧符号
            # （.init.text/.exit.text 地址错误）遮蔽新符号。
            try:
                gdb.execute("remove-symbol-file " + path, to_string=True)
            except gdb.error:
                pass
            gdb.execute(cmd, to_string=True)
            gdb.write("hello-symbols: {0} .text=0x{1:x} ({2} sections)\n"
                      .format(path, text, len(addrs) + 1))
            return

        raise gdb.GdbError("module 'hello' is not loaded")


HelloSymbols()
