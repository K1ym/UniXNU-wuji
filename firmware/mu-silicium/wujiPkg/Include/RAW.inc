  FILE FREEFORM = A1E235DE-E825-4591-9623-C43175811826 {
    SECTION UI = "SecParti.cfg"
    SECTION RAW = Binaries/wuji/RawFiles/SecParti.cfg
  }

!if $(USE_CUSTOM_DISPLAY_DRIVER) == 1
  FILE FREEFORM = C4CCD527-B94B-47FE-B6AA-40B2EF8F7C4A {
    SECTION UI = "Panel_wuji_rm693a0_tianma_dsc_cmd_dvt2.xml"
    SECTION RAW = Binaries/wuji/RawFiles/Panel_wuji_rm693a0_tianma_dsc_cmd_dvt2.xml
  }

  FILE FREEFORM = 114C5C2E-860D-4155-B7C5-66CA4D1E6F4D {
    SECTION UI = "Panel_wuji_rm693a0_tianma_dsc_cmd.xml"
    SECTION RAW = Binaries/wuji/RawFiles/Panel_wuji_rm693a0_tianma_dsc_cmd.xml
  }
!endif
