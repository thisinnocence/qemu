#include "qemu/osdep.h"
#include "qemu/typedefs.h"
#include "qemu/units.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qom/object.h"
#include "system/address-spaces.h"
#include "system/system.h"
#include "qapi/error.h"
#include "qobject/qlist.h"
#include "hw/loader.h"
#include "hw/qdev-properties.h"
#include "hw/boards.h"
#include "hw/arm/bsa.h"   // Common definitions for Arm Base System Architecture (BSA) platforms
#include "hw/arm/boot.h"
#include "hw/arm/smmuv3.h"
#include "hw/intc/arm_gicv3_common.h"
#include "hw/char/pl011.h"
#include "hw/misc/sec.h"
#include "target/arm/cpu.h"
#include "hw/arm/machines-qom.h"


#define NUM_IRQS 256  // Number of external interrupt lines to configure the GIC with

enum {VIRT_FIRMWARE, VIRT_MEM, VIRT_UART, VIRT_GIC_DIST, VIRT_GIC_REDIST,
      VIRT_SEC, VIRT_SMMU};

static MemMapEntry memmap[] = {
    /* 0x0 的 ROM 承载 -bios 镜像 */
    [VIRT_FIRMWARE]   = { 0x00000000, 128 * KiB },
    [VIRT_MEM]        = { GiB, 4 * GiB},
    [VIRT_UART]       = { 0x09000000, 0x00001000 },
    [VIRT_GIC_DIST]   = { 0x08000000, 0x00010000 },
    [VIRT_GIC_REDIST] = { 0x080A0000, 0x00F60000 },
    [VIRT_SEC]        = { 0x0A000000, SEC_MAX_VFS * SEC_VF_MMIO_SIZE },
    [VIRT_SMMU]       = { 0x0B000000, 0x00020000 },
};

static const int irqmap[] = {
    [VIRT_UART] = 1,
    [VIRT_SEC] = 8,
    [VIRT_SMMU] = 3,
};

struct MiniVirtMachineClass {
    MachineClass parent;
};
struct MiniVirtMachineState {
    MachineState parent;
    Notifier machine_done;
    MemMapEntry *memmap;
    const int *irqmap;
    DeviceState *gic;
    DeviceState *smmu;
    MemoryRegion ram;
    MemoryRegion firmware;
    struct arm_boot_info bootinfo;
};

#define TYPE_MINI_VIRT_MACHINE   MACHINE_TYPE_NAME("mini-virt")
OBJECT_DECLARE_TYPE(MiniVirtMachineState, MiniVirtMachineClass, MINI_VIRT_MACHINE)

static void create_gic(MiniVirtMachineState *vms, MemoryRegion *mem)
{
    MachineState *ms = MACHINE(vms);
    unsigned int smp_cpus = ms->smp.cpus;

    vms->gic = qdev_new(gicv3_class_name());
    qdev_prop_set_uint32(vms->gic, "revision", 3);
    qdev_prop_set_uint32(vms->gic, "num-cpu", smp_cpus);
    qdev_prop_set_uint32(vms->gic, "num-irq", NUM_IRQS + 32); // 0~31 is SGI/PPI

    uint32_t redist0_capacity = (vms->memmap[VIRT_GIC_REDIST].size / GICV3_REDIST_SIZE);
    uint32_t redist0_count = MIN(smp_cpus, redist0_capacity);
    QList *redist_region_count = qlist_new();
    qlist_append_int(redist_region_count, redist0_count);
    qdev_prop_set_array(vms->gic, "redist-region-count", redist_region_count);

    SysBusDevice *gicbusdev = SYS_BUS_DEVICE(vms->gic);
    sysbus_realize_and_unref(gicbusdev, &error_fatal);
    sysbus_mmio_map(gicbusdev, 0, vms->memmap[VIRT_GIC_DIST].base);
    sysbus_mmio_map(gicbusdev, 1, vms->memmap[VIRT_GIC_REDIST].base);

    for (int i = 0; i < smp_cpus; i++) {
        DeviceState *cpudev = DEVICE(qemu_get_cpu(i));
        int intidbase = NUM_IRQS + i * GIC_INTERNAL;
        qdev_connect_gpio_out(cpudev, 0, qdev_get_gpio_in(vms->gic, intidbase + ARCH_TIMER_NS_EL1_IRQ)); // arch timer
        sysbus_connect_irq(gicbusdev, i, qdev_get_gpio_in(cpudev, ARM_CPU_IRQ));
    }
}

static void create_cpu(MachineState *machine)
{
    MachineClass *mc = MACHINE_GET_CLASS(machine);
    unsigned int max_cpus = machine->smp.max_cpus;
    const CPUArchIdList *possible_cpus = mc->possible_cpu_arch_ids(machine);
    assert(possible_cpus->len == max_cpus);
    for (int i = 0; i < possible_cpus->len; i++) {
        Object *cpuobj = object_new(possible_cpus->cpus[i].type);
        /* mini-virt 不实现 EL3 firmware，固定从 EL2 启动以复用 TCG PSCI */
        if (object_property_find(cpuobj, "has_el3")) {
            object_property_set_bool(cpuobj, "has_el3", false, &error_fatal);
        }
        object_property_set_int(cpuobj, "mp-affinity", possible_cpus->cpus[i].arch_id, NULL);
        CPUState *cs = CPU(cpuobj);
        cs->cpu_index = i;
        qdev_realize(DEVICE(cpuobj), NULL, &error_fatal);
        object_unref(cpuobj);
    }
}

static void create_ram(MiniVirtMachineState *vms, MemoryRegion *sysmem)
{
    memory_region_init_ram(&vms->ram, NULL, "ram", memmap[VIRT_MEM].size, &error_fatal);
    memory_region_add_subregion(sysmem, memmap[VIRT_MEM].base, &vms->ram);
}

/* 在 reset vector 处映射只读 firmware ROM */
static void create_firmware(MiniVirtMachineState *vms, MemoryRegion *sysmem)
{
    memory_region_init_rom(&vms->firmware, NULL, "mini-virt.firmware",
                           vms->memmap[VIRT_FIRMWARE].size, &error_fatal);
    memory_region_add_subregion(sysmem, vms->memmap[VIRT_FIRMWARE].base,
                                &vms->firmware);
}

/* 只有传入 -bios/firmware 时才进入 firmware boot */
static bool load_firmware(MiniVirtMachineState *vms)
{
    MachineState *ms = MACHINE(vms);
    const char *bios_name = ms->firmware;
    g_autofree char *filename = NULL;
    ssize_t size;

    if (!bios_name) {
        return false;
    }

    filename = qemu_find_file(QEMU_FILE_TYPE_BIOS, bios_name);
    if (!filename) {
        error_report("Could not find firmware image '%s'", bios_name);
        exit(1);
    }

    /* 镜像在 reset 时自动写入 ROM */
    size = load_image_mr(filename, &vms->firmware);
    if (size < 0) {
        error_report("Could not load firmware image '%s'", filename);
        exit(1);
    }

    return true;
}

static void create_uart(const MiniVirtMachineState *vms, MemoryRegion *sysmem)
{
    hwaddr base = vms->memmap[VIRT_UART].base;
    int irq = vms->irqmap[VIRT_UART];
    DeviceState *dev = qdev_new(TYPE_PL011);
    qdev_prop_set_chr(dev, "chardev", serial_hd(0));

    SysBusDevice *s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_mmio_map(s, 0, base);
    sysbus_connect_irq(s, 0, qdev_get_gpio_in(vms->gic, irq));
}

static void create_smmu(MiniVirtMachineState *vms)
{
    DeviceState *dev = qdev_new(TYPE_ARM_SMMUV3);
    SysBusDevice *s = SYS_BUS_DEVICE(dev);

    qdev_prop_set_bit(dev, "system-bus-masters", true);
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_mmio_map(s, 0, vms->memmap[VIRT_SMMU].base);
    for (int i = 0; i < 4; i++) {
        sysbus_connect_irq(s, i, qdev_get_gpio_in(vms->gic,
                           vms->irqmap[VIRT_SMMU] + i));
    }

    vms->smmu = dev;
}

static void create_sec(const MiniVirtMachineState *vms)
{
    DeviceState *dev = qdev_new(TYPE_SEC_DEVICE);
    SysBusDevice *s = SYS_BUS_DEVICE(dev);

    qdev_prop_set_uint32(dev, "num-vfs", SEC_MAX_VFS);
    for (unsigned i = 0; i < SEC_MAX_VFS; i++) {
        /* machine 决定 VF 与 SID 的连线，guest 无法改写 SID */
        sec_set_dma_address_space(dev, i, i + 1,
            smmu_get_address_space(ARM_SMMU(vms->smmu), i + 1));
    }
    sysbus_realize_and_unref(s, &error_fatal);
    for (unsigned i = 0; i < SEC_MAX_VFS; i++) {
        sysbus_mmio_map(s, i, vms->memmap[VIRT_SEC].base +
                             i * SEC_VF_MMIO_SIZE);
        sysbus_connect_irq(s, i,
            qdev_get_gpio_in(vms->gic, vms->irqmap[VIRT_SEC] + i));
    }
}

static const CPUArchIdList *virt_possible_cpu_arch_ids(MachineState *ms)
{
    unsigned int max_cpus = ms->smp.max_cpus;
    if (ms->possible_cpus) {
        assert(ms->possible_cpus->len == max_cpus);
        return ms->possible_cpus;
    }
    ms->possible_cpus = g_malloc0(sizeof(CPUArchIdList) + sizeof(CPUArchId) * max_cpus);
    ms->possible_cpus->len = max_cpus;
    for (int i = 0; i < ms->possible_cpus->len; i++) {
        ms->possible_cpus->cpus[i].type = ms->cpu_type;
        ms->possible_cpus->cpus[i].arch_id = arm_build_mp_affinity(i, GICV3_TARGETLIST_BITS);
    }
    return ms->possible_cpus;
}

static void virt_machine_done(Notifier *notifier, void *data)
{
    MiniVirtMachineState *vms = container_of(notifier, MiniVirtMachineState, machine_done);
    MachineState *ms = MACHINE(vms);
    ARMCPU *cpu = ARM_CPU(first_cpu);
    struct arm_boot_info *info = &vms->bootinfo;
    AddressSpace *as = arm_boot_address_space(cpu, info);
    int ret = arm_load_dtb(info->dtb_start, info, info->dtb_limit, as, ms, cpu);
    assert(ret > 0);
}

static void mach_virt_init(MachineState *machine)
{
    MiniVirtMachineState *vms = MINI_VIRT_MACHINE(machine);
    vms->memmap = memmap;
    vms->irqmap = irqmap;
    MemoryRegion *sysmem = get_system_memory();

    create_cpu(machine);
    create_ram(vms, sysmem);
    create_gic(vms, sysmem);
    create_uart(vms, sysmem);
    create_smmu(vms);
    create_sec(vms);
    create_firmware(vms, sysmem);

    vms->bootinfo.ram_size = machine->ram_size;
    vms->bootinfo.loader_start = vms->memmap[VIRT_MEM].base;
    vms->bootinfo.skip_dtb_autoload = true;
    /* -bios 加载到 0x0 的 firmware ROM，CPU0 从 reset vector 开始执行 */
    vms->bootinfo.firmware_loaded = load_firmware(vms);
    /* 复用 ARM boot helper 的 PSCI 仿真，CPU0 启动后其余 CPU 等待 CPU_ON */
    vms->bootinfo.psci_conduit = QEMU_PSCI_CONDUIT_SMC;

    arm_load_kernel(ARM_CPU(first_cpu), machine, &vms->bootinfo); // load kernel
    vms->machine_done.notify = virt_machine_done; // load dtb
    qemu_add_machine_init_done_notifier(&vms->machine_done);
}

static void virt_instance_init(Object *obj) {}

static void virt_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    mc->init = mach_virt_init;
    mc->desc = "mini-virt ARM Machine";
    mc->max_cpus = 512;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a57");
    mc->possible_cpu_arch_ids = virt_possible_cpu_arch_ids;
}

static const TypeInfo mini_virt_machine_info = {
    .name = TYPE_MINI_VIRT_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(MiniVirtMachineState),
    .class_size = sizeof(MiniVirtMachineClass),
    .class_init = virt_machine_class_init,
    .instance_init = virt_instance_init,
    .interfaces = arm_machine_interfaces,
};

static void mini_virt_machine_init(void)
{
    type_register_static(&mini_virt_machine_info);
}

type_init(mini_virt_machine_init);
