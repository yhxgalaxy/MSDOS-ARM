# Readme
你有想过在ARM上运行MSDOS吗？

Do you think want running MS-DOS on ARM?

这个仓库就是移植ARM的

this repo is MS-DOS for ARM

未来该仓库可能会改名称

In future this repo maybe rename

内置8086解释器，转译正常DOS程序

Built-in 8086 interpreter, translates standard DOS programmes

---------------------------------------
## WARNING 警告

本仓库的全部代码由中国AI“豆包”基于Microsoft开源的DOS源码制作，可能随时崩溃，仅供研究使用。

All code in this repository is created by the Chinese AI 'Doubao' based on Microsoft's open-source DOS source code and may crash at any time, for research purposes only.

---------------------------------------

## 已知问题 Knows Problems

只支持 FAT12/FAT16 单分区（无分区表，整盘即 C:），不支持 FAT32、
多分区、逻辑盘符 D: 以后。

Only FAT12/FAT16 single partitions are supported (no partition table, the entire disk is C:), FAT32, multiple partitions, and logical drives such as D: are not supported.

8086 解释器不实现保护模式、协处理器、INT 13h 直接 BIOS 磁盘调用、
以及 EMS/XMS；依赖这些的 DOS 工具无法运行。

The 8086 interpreter does not implement protected mode, coprocessor, INT 13h direct BIOS disk calls, and EMS/XMS; DOS utilities that rely on these cannot operate.

FCB（AH=0F/10/11/12/14/15/16/17/1A/21/22/23/27/28）只做了最小兼容，
COMMAND.COM 之外的多数 4.0 工具（DEBUG、EDLIN、FDISK、FORMAT）
依赖更强的 FCB/EXEC 语义，未验证可跑。

FCB (AH=0F/10/11/12/14/15/16/17/1A/21/22/23/27/28) only provides minimal compatibility, most tools in 4.0 beyond COMMAND.COM (DEBUG, EDLIN, FDISK, FORMAT) rely on more advanced FCB/EXEC semantics and have not been verified to run.

原版 COMMAND.COM 未使用：改由 shell.c 提供命令解释器（同样接受
INT 21h 契约），因此不支持批处理脚本（.BAT / %1 参数替换 /
AUTOEXEC.BAT），也不支持 > >> | 重定向。

The original COMMAND.COM was not used: the command interpreter is provided instead by shell.c (which also accepts INT 21h calls), and therefore batch scripts (.BAT / %1 parameter substitution / AUTOEXEC.BAT) are not supported, nor are > >> | redirections.

不支持 TSR、INT 27h、设备驱动 DEVICE= 装载；无 CONFIG.SYS 解析。

Does not support TSR, INT 27h, device driver DEVICE= load; no CONFIG.SYS parsing.

无用户/权限概念，无网络、无打印（PRINT/LPT1 未实现）。

 no concept of users or permissions, and no network or printing (PRINT/LPT1 not implemented).
