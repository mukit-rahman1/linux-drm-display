PROJECT := ltdc-bringup

PROJECT_DIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
REPO_ROOT := $(abspath $(PROJECT_DIR)/../..)
WORKSPACE_DIR := $(abspath $(PROJECT_DIR)/../../..)
CUBE_U5_ROOT ?= $(WORKSPACE_DIR)/STM32CubeU5
BSP_ROOT ?= $(CUBE_U5_ROOT)/Drivers/BSP/STM32U5G9J-DK2

PATH_TOOLCHAIN_BIN := $(patsubst %/,%,$(dir $(shell command -v arm-none-eabi-gcc 2>/dev/null)))
CUBEIDE_TOOLCHAIN_BIN := $(firstword $(wildcard /Applications/STM32CubeIDE.app/Contents/Eclipse/plugins/com.st.stm32cube.ide.mcu.externaltools.gnu-tools-for-stm32.*.macosaarch64_*/tools/bin))
TOOLCHAIN_BIN ?= $(if $(PATH_TOOLCHAIN_BIN),$(PATH_TOOLCHAIN_BIN),$(CUBEIDE_TOOLCHAIN_BIN))
CC := $(if $(TOOLCHAIN_BIN),$(TOOLCHAIN_BIN)/arm-none-eabi-gcc,arm-none-eabi-gcc)
OBJCOPY := $(if $(TOOLCHAIN_BIN),$(TOOLCHAIN_BIN)/arm-none-eabi-objcopy,arm-none-eabi-objcopy)
SIZE := $(if $(TOOLCHAIN_BIN),$(TOOLCHAIN_BIN)/arm-none-eabi-size,arm-none-eabi-size)
PATH_PROGRAMMER := $(shell command -v STM32_Programmer_CLI 2>/dev/null)
CUBEIDE_PROGRAMMER := $(firstword $(wildcard /Applications/STM32CubeIDE.app/Contents/Eclipse/plugins/com.st.stm32cube.ide.mcu.externaltools.cubeprogrammer.macosaarch64_*/tools/bin/STM32_Programmer_CLI))
PROGRAMMER ?= $(if $(PATH_PROGRAMMER),$(PATH_PROGRAMMER),$(CUBEIDE_PROGRAMMER))

BUILD_DIR := $(PROJECT_DIR)/build
HAL_DIR := $(CUBE_U5_ROOT)/Drivers/STM32U5xx_HAL_Driver
CMSIS_DIR := $(CUBE_U5_ROOT)/Drivers/CMSIS
DEVICE_DIR := $(CMSIS_DIR)/Device/ST/STM32U5xx
USBX_DIR := $(CUBE_U5_ROOT)/Middlewares/ST/usbx
USBX_CORE_DIR := $(USBX_DIR)/common/core
USBX_DCD_DIR := $(USBX_DIR)/common/usbx_stm32_device_controllers

USBX_SOURCES := \
  $(wildcard $(USBX_CORE_DIR)/src/ux_device_*.c) \
  $(wildcard $(USBX_CORE_DIR)/src/ux_system_*.c) \
  $(wildcard $(USBX_CORE_DIR)/src/ux_utility_*.c) \
  $(wildcard $(USBX_DCD_DIR)/*.c)

C_SOURCES := \
  $(PROJECT_DIR)/src/main.c \
  $(PROJECT_DIR)/src/stm32u5xx_it.c \
  $(PROJECT_DIR)/src/usb_display.c \
  $(PROJECT_DIR)/src/ux_interrupt.c \
  $(BSP_ROOT)/stm32u5g9j_discovery_lcd.c \
  $(DEVICE_DIR)/Source/Templates/system_stm32u5xx.c \
  $(HAL_DIR)/Src/stm32u5xx_hal.c \
  $(HAL_DIR)/Src/stm32u5xx_hal_cortex.c \
  $(HAL_DIR)/Src/stm32u5xx_hal_dma.c \
  $(HAL_DIR)/Src/stm32u5xx_hal_dma2d.c \
  $(HAL_DIR)/Src/stm32u5xx_hal_dma_ex.c \
  $(HAL_DIR)/Src/stm32u5xx_hal_flash.c \
  $(HAL_DIR)/Src/stm32u5xx_hal_flash_ex.c \
  $(HAL_DIR)/Src/stm32u5xx_hal_gpio.c \
  $(HAL_DIR)/Src/stm32u5xx_hal_icache.c \
  $(HAL_DIR)/Src/stm32u5xx_hal_ltdc.c \
  $(HAL_DIR)/Src/stm32u5xx_hal_ltdc_ex.c \
  $(HAL_DIR)/Src/stm32u5xx_hal_pwr.c \
  $(HAL_DIR)/Src/stm32u5xx_hal_pwr_ex.c \
  $(HAL_DIR)/Src/stm32u5xx_hal_pcd.c \
  $(HAL_DIR)/Src/stm32u5xx_hal_pcd_ex.c \
  $(HAL_DIR)/Src/stm32u5xx_hal_rcc.c \
  $(HAL_DIR)/Src/stm32u5xx_hal_rcc_ex.c \
  $(HAL_DIR)/Src/stm32u5xx_hal_tim.c \
  $(HAL_DIR)/Src/stm32u5xx_hal_tim_ex.c \
  $(HAL_DIR)/Src/stm32u5xx_ll_usb.c \
  $(USBX_SOURCES)

ASM_SOURCES := $(DEVICE_DIR)/Source/Templates/gcc/startup_stm32u5g9xx.s

INCLUDES := \
  -I$(PROJECT_DIR)/include \
  -I$(BSP_ROOT) \
  -I$(CUBE_U5_ROOT)/Drivers/BSP/STM32U5G9J-DK2 \
  -I$(CUBE_U5_ROOT)/Drivers/BSP/Components/Common \
  -I$(CUBE_U5_ROOT)/Drivers/BSP/Components/rk050hr18 \
  -I$(REPO_ROOT)/protocol \
  -I$(HAL_DIR)/Inc \
  -I$(HAL_DIR)/Inc/Legacy \
  -I$(CMSIS_DIR)/Include \
  -I$(DEVICE_DIR)/Include \
  -I$(USBX_CORE_DIR)/inc \
  -I$(USBX_DIR)/ports/generic/inc \
  -I$(USBX_DCD_DIR)

CPU_FLAGS := -mcpu=cortex-m33 -mfpu=fpv5-sp-d16 -mfloat-abi=hard -mthumb
DEFINES := -DUSE_HAL_DRIVER -DSTM32U5G9xx -DUX_INCLUDE_USER_DEFINE_FILE
OPTIMIZATION ?= -O2
CFLAGS := $(CPU_FLAGS) $(DEFINES) $(INCLUDES) -std=gnu11 $(OPTIMIZATION) -g3 \
  -ffunction-sections -fdata-sections -Wall -Wextra -MMD -MP
ASFLAGS := $(CPU_FLAGS) $(DEFINES) -x assembler-with-cpp -g3 -MMD -MP
LDFLAGS := $(CPU_FLAGS) \
  -T$(PROJECT_DIR)/linker/STM32U5G9ZJTXQ_FLASH.ld \
  --specs=nosys.specs --specs=nano.specs -static \
  -Wl,--gc-sections -Wl,-Map=$(BUILD_DIR)/$(PROJECT).map \
  -Wl,--start-group -lc -lm -Wl,--end-group

C_OBJECTS := $(addprefix $(BUILD_DIR)/,$(notdir $(C_SOURCES:.c=.o)))
ASM_OBJECTS := $(addprefix $(BUILD_DIR)/,$(notdir $(ASM_SOURCES:.s=.o)))
OBJECTS := $(C_OBJECTS) $(ASM_OBJECTS)
DEPENDENCIES := $(OBJECTS:.o=.d)

vpath %.c $(sort $(dir $(C_SOURCES)))
vpath %.s $(sort $(dir $(ASM_SOURCES)))

.PHONY: all clean check-deps flash

all: check-deps $(BUILD_DIR)/$(PROJECT).elf $(BUILD_DIR)/$(PROJECT).bin

check-deps:
	@test -x "$(CC)" || { echo "ARM compiler not found: $(CC)"; exit 1; }
	@test -d "$(CUBE_U5_ROOT)" || { echo "CubeU5 not found: $(CUBE_U5_ROOT)"; exit 1; }
	@test -f "$(BSP_ROOT)/stm32u5g9j_discovery_lcd.c" || { echo "DK2 BSP not found: $(BSP_ROOT)"; echo "Initialize CubeU5 submodules with: git -C $(CUBE_U5_ROOT) submodule update --init --recursive"; exit 1; }

$(BUILD_DIR):
	@mkdir -p "$@"

$(BUILD_DIR)/%.o: %.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c "$<" -o "$@"

$(BUILD_DIR)/%.o: %.s | $(BUILD_DIR)
	$(CC) $(ASFLAGS) -c "$<" -o "$@"

$(BUILD_DIR)/$(PROJECT).elf: $(OBJECTS)
	$(CC) $(OBJECTS) $(LDFLAGS) -o "$@"
	$(SIZE) "$@"

$(BUILD_DIR)/$(PROJECT).bin: $(BUILD_DIR)/$(PROJECT).elf
	$(OBJCOPY) -O binary "$<" "$@"

flash: all
	@test -x "$(PROGRAMMER)" || { echo "STM32CubeProgrammer CLI not found"; exit 1; }
	$(PROGRAMMER) -c port=SWD -w "$(BUILD_DIR)/$(PROJECT).elf" -v -rst

clean:
	rm -f $(BUILD_DIR)/*.o $(BUILD_DIR)/*.d \
	  $(BUILD_DIR)/$(PROJECT).elf $(BUILD_DIR)/$(PROJECT).bin \
	  $(BUILD_DIR)/$(PROJECT).map

-include $(DEPENDENCIES)
