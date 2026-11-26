// Modified from Waveshare's example driver: an unmountable card is formatted with 32 KB clusters (see
// formatCard) instead of by SD_MMC.begin(), which always uses 512-byte clusters, and SD_Format() erases and
// repartitions the whole card on request.
#include "SD_Card.h"
#include "esp_task_wdt.h"
#include "esp_vfs_fat.h"
#include "driver/sdmmc_host.h"
#include "sdmmc_cmd.h"

bool SDCard_Flag = false;
bool SDCard_Finish = false;

uint16_t SDCard_Size = 0;
uint16_t Flash_Size = 0;

void SD_D3_Dis(){
  Set_EXIO(EXIO_PIN4, Low);
  vTaskDelay(pdMS_TO_TICKS(5));
}

void SD_D3_EN(){
  Set_EXIO(EXIO_PIN4, High);
  vTaskDelay(pdMS_TO_TICKS(5));
}

// SD_MMC.begin(..., format_if_mount_failed=true) formats with 512-byte clusters: on a 128 GB card that is
// ~1 GB of FAT to write over the 1-bit bus, minutes of boot. A new SDXC card is exFAT, which this core's
// FatFs cannot read (FF_FS_EXFAT 0), so it always lands here once. Same slot setup as SD_MMC.begin(),
// mounted only long enough to format as FAT32 with 32 KB clusters (~16 MB of FAT), then released.
// The same slot SD_MMC.begin() sets up, mounted through ESP-IDF directly: Arduino keeps the card handle
// that formatting needs to itself.
static esp_err_t rawMount(bool formatIfNoFs, sdmmc_card_t** card) {
  sdmmc_host_t host = SDMMC_HOST_DEFAULT();
  host.slot = SDMMC_HOST_SLOT_1;
  host.flags = SDMMC_HOST_FLAG_1BIT;
  host.max_freq_khz = SDMMC_FREQ_DEFAULT;

  sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
  slot.clk = (gpio_num_t)SD_CLK_PIN;
  slot.cmd = (gpio_num_t)SD_CMD_PIN;
  slot.d0 = (gpio_num_t)SD_D0_PIN;
  slot.width = 1;

  esp_vfs_fat_sdmmc_mount_config_t cfg = {
    .format_if_mount_failed = formatIfNoFs,   // only formats when there is no FAT filesystem, not on a card error
    .max_files = 1,
    .allocation_unit_size = 32 * 1024,
    .disk_status_check_enable = false,
    .use_one_fat = false
  };
  return esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot, &cfg, card);
}

static bool formatCard() {
  printf("SD: no FAT filesystem, formatting FAT32 with 32 KB clusters (erases the card)\r\n");
  sdmmc_card_t* card = NULL;
  esp_err_t ret = rawMount(true, &card);
  if (ret != ESP_OK) {
    printf("SD: format failed (0x%x)\r\n", ret);
    return false;
  }
  esp_vfs_fat_sdcard_unmount("/sdcard", card);
  printf("SD: format done\r\n");
  return true;
}

// Erases the whole card: one partition over all of it (ESP-IDF's format runs f_fdisk with 100% before
// f_mkfs), FAT32 with 32 KB clusters. A card that came with a small FAT partition and others the ESP32
// cannot read (an old Raspberry Pi card: 512 MB boot + Linux) gets its full size back.
esp_err_t SD_Format() {
  printf("SD: formatting the whole card\r\n");
  SD_MMC.end();
  SDCard_Flag = false;

  sdmmc_card_t* card = NULL;
  esp_err_t ret = rawMount(true, &card);
  if (ret == ESP_OK) {
    esp_vfs_fat_mount_config_t cfg = {
      .format_if_mount_failed = true,
      .max_files = 1,
      .allocation_unit_size = 32 * 1024,
      .disk_status_check_enable = false,
      .use_one_fat = false
    };
    ret = esp_vfs_fat_sdcard_format_cfg("/sdcard", card, &cfg);
    esp_vfs_fat_sdcard_unmount("/sdcard", card);
  }
  printf("SD: format %s (0x%x)\r\n", ret == ESP_OK ? "done" : "failed", ret);

  // back on SD_MMC either way, so the card is usable again if it can be
  if (SD_MMC.begin("/sdcard", true, false) && SD_MMC.cardType() != CARD_NONE) {
    SDCard_Flag = true;
    printf("SD: %llu MB after format\r\n", SD_MMC.totalBytes() / (1024 * 1024));
  }
  return ret;
}

esp_err_t SD_Init() {
  // Initialize flags to a safe state
  SDCard_Flag = false;
  SDCard_Finish = false;

  // SD MMC
  if(!SD_MMC.setPins(SD_CLK_PIN, SD_CMD_PIN, SD_D0_PIN, -1, -1, -1)){
    printf("SD MMC: Pin change failed!\r\n");
    return ESP_FAIL;
  }

  // Enable SD card D3 line
  SD_D3_EN();

  // Try to mount the SD card - reduced retries for faster boot
  int retry_count = 0;
  bool sd_initialized = false;

  while (retry_count < 2 && !sd_initialized) {
    esp_task_wdt_reset(); // Feed watchdog
    sd_initialized = SD_MMC.begin("/sdcard", true, false);   // never formats; formatCard() does that
    if (!sd_initialized) {
      printf("SD init attempt %d failed\r\n", retry_count + 1);
      vTaskDelay(pdMS_TO_TICKS(50)); // Reduced delay
      retry_count++;
    }
  }

  if (!sd_initialized && formatCard()) {
    esp_task_wdt_reset();
    sd_initialized = SD_MMC.begin("/sdcard", true, false);
  }

  if (sd_initialized) {
    printf("SD card initialization successful!\r\n");
  } else {
    printf("SD card initialization failed after %d attempts!\r\n", retry_count);
    return ESP_FAIL;
  }
  
  // Check card type
  uint8_t cardType = SD_MMC.cardType();
  if(cardType == CARD_NONE){
    printf("No SD card attached\r\n");
    SD_MMC.end(); // Clean up if no card
    return ESP_FAIL;
  }
  
  // Card is present and initialized
  printf("SD Card Type: ");
  if(cardType == CARD_MMC){
    printf("MMC\r\n");
  } else if(cardType == CARD_SD){
    printf("SDSC\r\n");
  } else if(cardType == CARD_SDHC){
    printf("SDHC\r\n");
  } else {
    printf("UNKNOWN\r\n");
  }
  
  // Get and display card information
  uint64_t totalBytes = SD_MMC.totalBytes();
  uint64_t usedBytes = SD_MMC.usedBytes();
  SDCard_Size = totalBytes/(1024*1024);
  printf("Total space: %llu MB\r\n", totalBytes/(1024*1024));
  printf("Used space: %llu MB\r\n", usedBytes/(1024*1024));
  printf("Free space: %llu MB\r\n", (totalBytes - usedBytes)/(1024*1024));
  
  // Set flags indicating successful initialization
  SDCard_Flag = true;
  SDCard_Finish = true;
  
  return ESP_OK;
}

bool SD_IsAvailable() {
  return SDCard_Flag && SD_MMC.cardType() != CARD_NONE;
}

void SD_End() {
  if (SDCard_Flag) {
    SD_MMC.end();
    SDCard_Flag = false;
  }
}

bool File_Search(const char* directory, const char* fileName) {
  // Check if SD is available before proceeding
  if (!SD_IsAvailable()) {
    printf("SD card not available for file search\r\n");
    return false;
  }
  
  File Path = SD_MMC.open(directory);
  if (!Path) {
    printf("Path: <%s> does not exist\r\n", directory);
    return false;
  }
  
  File file = Path.openNextFile();
  while (file) {
    if (strcmp(file.name(), fileName) == 0) {
      if (strcmp(directory, "/") == 0)
        printf("File '%s%s' found in root directory.\r\n", directory, fileName);
      else
        printf("File '%s/%s' found in root directory.\r\n", directory, fileName);
      Path.close();
      return true;
    }
    file = Path.openNextFile();
  }
  
  if (strcmp(directory, "/") == 0)
    printf("File '%s%s' not found in root directory.\r\n", directory, fileName);
  else
    printf("File '%s/%s' not found in root directory.\r\n", directory, fileName);
  
  Path.close();
  return false;
}

uint16_t Folder_retrieval(const char* directory, const char* fileExtension, char File_Name[][100], uint16_t maxFiles) {
  // Check if SD is available before proceeding
  if (!SD_IsAvailable()) {
    printf("SD card not available for folder retrieval\r\n");
    return 0;
  }
  
  File Path = SD_MMC.open(directory);
  if (!Path) {
    printf("Path: <%s> does not exist\r\n", directory);
    return 0;
  }
  
  uint16_t fileCount = 0;
  char filePath[100];
  File file = Path.openNextFile();
  
  while (file && fileCount < maxFiles) {
    if (!file.isDirectory() && strstr(file.name(), fileExtension)) {
      strncpy(File_Name[fileCount], file.name(), 99);
      File_Name[fileCount][99] = '\0'; // Ensure null termination
      
      if (strcmp(directory, "/") == 0) {
        snprintf(filePath, 100, "%s%s", directory, file.name());
      } else {
        snprintf(filePath, 100, "%s/%s", directory, file.name());
      }
      
      printf("File found: %s\r\n", filePath);
      fileCount++;
    }
    file = Path.openNextFile();
  }
  
  Path.close();
  
  if (fileCount > 0) {
    printf("Retrieved %d %s files\r\n", fileCount, fileExtension);
    return fileCount;
  } else {
    printf("No files with extension '%s' found in directory: %s\r\n", fileExtension, directory);
    return 0;
  }
}

void Flash_test() {
  printf("/********** RAM Test**********/\r\n");
  // Get Flash size
  uint32_t flashSize = ESP.getFlashChipSize();
  Flash_Size = flashSize/1024/1024;
  printf("Flash size: %d MB \r\n", Flash_Size);
  printf("/******* RAM Test Over********/\r\n\r\n");
}