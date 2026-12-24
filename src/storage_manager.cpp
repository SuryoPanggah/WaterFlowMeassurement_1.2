#include "storage_manager.h"
#include "config.h"
#include <Wire.h>
#include <SPI.h>
#include <SD.h>
#include <FRAM.h>

static FRAM fram;
static bool framReady = false;
static bool sdReady = false;
static uint8_t activeFramAddress = FRAM_I2C_ADDRESS;

// In-memory cache of pre-loaded customer sites from /customers/sites.csv
static String preloadedSites[MAX_PRELOADED_SITES];
static uint16_t preloadedSiteCount = 0;

// =========================================================================
// FRAM MEMORY MAP (Total Capacity: 32,768 Bytes on MB85RC256V)
// =========================================================================
// 0x0000 - 0x0003 : Magic Header (0x57415452 = "WATR")
// 0x0004 - 0x0007 : Float - Flow K-Factor
// 0x0008 - 0x000B : Float - Pressure Zero Offset
// 0x000C - 0x000D : uint16_t - Total Stored Log Count (0 to 15)
// 0x0010 - 0x0013 : uint32_t - Lifetime Sequential Log ID Counter
// 0x0014 - 0x0017 : Float - Max Pressure Transmitter Rating (Bar)
// 0x0018 - 0x001B : uint32_t - Log format version
// 0x0100 onwards  : Array of TestLog structs (52 bytes * 15 = 780 bytes)
// =========================================================================
#define ADDR_MAGIC_HEADER 0x0000
#define ADDR_FLOW_K_FACTOR 0x0004
#define ADDR_PRESSURE_OFFSET 0x0008
#define ADDR_LOG_COUNT 0x000C
#define ADDR_NEXT_LOG_ID 0x0010
#define ADDR_MAX_PRESSURE_BAR 0x0014
#define ADDR_LOG_FORMAT_VERSION 0x0018
#define ADDR_LOGS_START 0x0100

#define FRAM_MAGIC_VALUE 0x57415452UL
#define LOG_FORMAT_VERSION 3

static bool probeI2CAddress(uint8_t address)
{
    Wire.beginTransmission(address);
    return (Wire.endTransmission() == 0);
}

static void scanI2CBus()
{
    Serial.println("[Storage] I2C scan:");
    uint8_t foundCount = 0;
    for (uint8_t address = 1; address < 127; address++)
    {
        if (probeI2CAddress(address))
        {
            Serial.print("[Storage] Device found at 0x");
            if (address < 16)
                Serial.print("0");
            Serial.println(address, HEX);
            foundCount++;
        }
    }
    if (foundCount == 0)
        Serial.println("[Storage] No I2C devices found.");
}

static bool writeFramBytes(uint16_t memAddr, const uint8_t *data, uint16_t size)
{
    while (size > 0)
    {
        uint8_t chunkSize = (size > 24) ? 24 : size;
        Wire.beginTransmission(activeFramAddress);
        Wire.write((uint8_t)(memAddr >> 8));
        Wire.write((uint8_t)(memAddr & 0xFF));
        for (uint8_t i = 0; i < chunkSize; i++)
            Wire.write(data[i]);

        if (Wire.endTransmission() != 0)
            return false;

        memAddr += chunkSize;
        data += chunkSize;
        size -= chunkSize;
        delayMicroseconds(500);
    }
    return true;
}

static bool readFramBytes(uint16_t memAddr, uint8_t *data, uint16_t size)
{
    while (size > 0)
    {
        uint8_t chunkSize = (size > 24) ? 24 : size;
        Wire.beginTransmission(activeFramAddress);
        Wire.write((uint8_t)(memAddr >> 8));
        Wire.write((uint8_t)(memAddr & 0xFF));
        if (Wire.endTransmission() != 0)
            return false;

        if (Wire.requestFrom(activeFramAddress, chunkSize) != chunkSize)
            return false;
        for (uint8_t i = 0; i < chunkSize; i++)
            data[i] = Wire.read();

        memAddr += chunkSize;
        data += chunkSize;
        size -= chunkSize;
        delayMicroseconds(500);
    }
    return true;
}

static void appendLogToSDBackup(const TestLog &log)
{
    if (!sdReady)
        return;

    if (!SD.exists("/logs"))
    {
        SD.mkdir("/logs");
    }

    bool writeHeader = !SD.exists("/logs/audit_backup.csv");
    File f = SD.open("/logs/audit_backup.csv", FILE_APPEND);
    if (!f)
        return;

    if (writeHeader)
    {
        f.println("ID,SITE_ADDRESS,MODE,DURATION,VOLUME,MIN_PRESSURE,AVERAGE_PRESSURE,PEAK_PRESSURE,STATUS");
    }
    f.println(formatLogAsCSV(log));
    f.close();
}

bool initStorageManager()
{
    // 1. Mount MB85RC256V FRAM over I2C
    Wire.setClock(100000);
    int framInitResult = -12;
    uint8_t framAddress = 0;

    const uint32_t clockRates[] = {100000UL};
    for (uint8_t clockIndex = 0; clockIndex < 1; clockIndex++)
    {
        Wire.setClock(clockRates[clockIndex]);
        for (uint8_t address = 0x50; address <= 0x57; address++)
        {
            if (!probeI2CAddress(address))
                continue;

            framInitResult = fram.begin(address);
            if (framInitResult == FRAM_OK)
            {
                framAddress = address;
                activeFramAddress = address;
                break;
            }
        }
        if (framAddress != 0)
            break;
        delay(50);
    }

    if (framAddress == 0)
    {
        Serial.print("[Storage] ERROR: MB85RC256V FRAM not found. Last code: ");
        if (framInitResult == FRAM_ERROR_CONNECT)
            Serial.println("FRAM_ERROR_CONNECT (-12)");
        else if (framInitResult == FRAM_ERROR_I2C)
            Serial.println("FRAM_ERROR_I2C (-11)");
        else
            Serial.println(framInitResult);
        scanI2CBus();
        framReady = false;
    }
    else
    {
        framReady = true;
        uint32_t magic = fram.read32(ADDR_MAGIC_HEADER);
        if (magic != FRAM_MAGIC_VALUE)
        {
            Serial.println("[Storage] Blank FRAM detected. Formatting initial memory map...");
            fram.write32(ADDR_MAGIC_HEADER, FRAM_MAGIC_VALUE);
            saveCalibrationToFRAM(DEFAULT_FLOW_K_FACTOR, DEFAULT_PRESSURE_OFFSET, DEFAULT_MAX_PRESSURE_BAR);
            uint8_t countBytes[2] = {0, 0};
            uint32_t nextId = 1;
            uint32_t formatVersion = LOG_FORMAT_VERSION;
            writeFramBytes(ADDR_LOG_COUNT, countBytes, sizeof(countBytes));
            writeFramBytes(ADDR_NEXT_LOG_ID, (uint8_t *)&nextId, sizeof(nextId));
            writeFramBytes(ADDR_LOG_FORMAT_VERSION, (uint8_t *)&formatVersion, sizeof(formatVersion));
        }
        else
        {
            Serial.println("[Storage] FRAM mounted successfully.");
            if (fram.read32(ADDR_LOG_FORMAT_VERSION) != LOG_FORMAT_VERSION)
            {
                Serial.println("[Storage] Old log format detected. Clearing incompatible logs.");
                uint8_t countBytes[2] = {0, 0};
                uint32_t nextId = 1;
                uint32_t formatVersion = LOG_FORMAT_VERSION;
                writeFramBytes(ADDR_LOG_COUNT, countBytes, sizeof(countBytes));
                writeFramBytes(ADDR_NEXT_LOG_ID, (uint8_t *)&nextId, sizeof(nextId));
                writeFramBytes(ADDR_LOG_FORMAT_VERSION, (uint8_t *)&formatVersion, sizeof(formatVersion));
            }
        }
    }

    // 2. Mount microSD card on shared SPI bus (deselect TFT CS first)
    pinMode(TFT_CS_PIN, OUTPUT);
    digitalWrite(TFT_CS_PIN, HIGH);
    pinMode(SD_CS_PIN, OUTPUT);
    digitalWrite(SD_CS_PIN, HIGH);

    SPI.begin(TFT_SCK_PIN, TFT_MISO_PIN, TFT_MOSI_PIN, SD_CS_PIN);
    if (!SD.begin(SD_CS_PIN, SPI))
    {
        Serial.println("[Storage] No microSD card detected (or mount failed).");
        sdReady = false;
    }
    else
    {
        sdReady = true;
        Serial.println("[Storage] microSD card mounted successfully.");
        reloadSitesFromSD();
    }

    return framReady;
}

// =========================================================================
// CALIBRATION PERSISTENCE (FRAM)
// =========================================================================
void saveCalibrationToFRAM(float kFactor, float pressureOffset, float maxPressureBar)
{
    if (!framReady)
        return;
    fram.writeFloat(ADDR_FLOW_K_FACTOR, kFactor);
    fram.writeFloat(ADDR_PRESSURE_OFFSET, pressureOffset);
    fram.writeFloat(ADDR_MAX_PRESSURE_BAR, maxPressureBar);
    Serial.println("[Storage] Calibration saved to FRAM.");
}

void loadCalibrationFromFRAM(float &kFactor, float &pressureOffset, float &maxPressureBar)
{
    if (!framReady)
    {
        kFactor = DEFAULT_FLOW_K_FACTOR;
        pressureOffset = DEFAULT_PRESSURE_OFFSET;
        maxPressureBar = DEFAULT_MAX_PRESSURE_BAR;
        return;
    }
    kFactor = fram.readFloat(ADDR_FLOW_K_FACTOR);
    pressureOffset = fram.readFloat(ADDR_PRESSURE_OFFSET);
    maxPressureBar = fram.readFloat(ADDR_MAX_PRESSURE_BAR);

    if (isnan(kFactor) || kFactor <= 0.1f)
        kFactor = DEFAULT_FLOW_K_FACTOR;
    if (isnan(pressureOffset))
        pressureOffset = DEFAULT_PRESSURE_OFFSET;
    if (isnan(maxPressureBar) || maxPressureBar <= 0.5f || maxPressureBar > 100.0f)
    {
        maxPressureBar = DEFAULT_MAX_PRESSURE_BAR;
    }
}

// =========================================================================
// MICROSD CUSTOMER SITE PRE-LOAD (/customers/sites.csv)
// =========================================================================
bool isSDCardReady()
{
    return sdReady;
}

uint16_t reloadSitesFromSD()
{
    preloadedSiteCount = 0;
    if (!sdReady)
        return 0;

    if (!SD.exists(SD_SITES_CSV_PATH))
    {
        Serial.println("[Storage] /customers/sites.csv not found on SD.");
        return 0;
    }

    File file = SD.open(SD_SITES_CSV_PATH, FILE_READ);
    if (!file)
    {
        Serial.println("[Storage] Failed to open /customers/sites.csv.");
        return 0;
    }

    bool firstLine = true;
    while (file.available() && preloadedSiteCount < MAX_PRELOADED_SITES)
    {
        String line = file.readStringUntil('\n');
        line.trim();
        if (line.length() == 0)
            continue;

        // Support either 1-column ("JL SUDIRMAN 12") or 2-column ("CUST01,JL SUDIRMAN 12")
        int commaIdx = line.indexOf(',');
        String siteStr = (commaIdx >= 0) ? line.substring(commaIdx + 1) : line;
        siteStr.replace("\"", "");
        siteStr.trim();

        // Skip common CSV header rows on the first line
        if (firstLine)
        {
            firstLine = false;
            String upper = siteStr;
            upper.toUpperCase();
            if (upper == "SITE" || upper == "SITE_ADDRESS" || upper == "ADDRESS" || upper == "ALAMAT")
            {
                continue;
            }
        }

        if (siteStr.length() > 0)
        {
            if (siteStr.length() > 23)
                siteStr = siteStr.substring(0, 23);
            preloadedSites[preloadedSiteCount++] = siteStr;
        }
    }

    file.close();
    Serial.print("[Storage] Loaded sites from SD: ");
    Serial.println(preloadedSiteCount);
    return preloadedSiteCount;
}

uint16_t getPreloadedSiteCount()
{
    return preloadedSiteCount;
}

String getPreloadedSite(uint16_t index)
{
    if (index >= preloadedSiteCount)
        return "";
    return preloadedSites[index];
}
SiteSaveResult saveSiteToSD(const String &site)
{
    String newSite = site;
    newSite.trim();

    // Validasi alamat
    if (!sdReady || newSite.length() == 0 || newSite.length() > 23)
        return SITE_SAVE_ERROR;

    // Pastikan folder customers tersedia
    if (!SD.exists("/customers"))
    {
        if (!SD.mkdir("/customers"))
            return SITE_SAVE_ERROR;
    }

    // Muat daftar lokasi terbaru
    reloadSitesFromSD();

    // Periksa duplikasi (tidak membedakan huruf besar/kecil)
    for (uint16_t i = 0; i < preloadedSiteCount; i++)
    {
        String existingSite = preloadedSites[i];
        existingSite.trim();

        if (existingSite.equalsIgnoreCase(newSite))
            return SITE_SAVE_DUPLICATE;
    }

    // Periksa kapasitas daftar
    if (preloadedSiteCount >= MAX_PRELOADED_SITES)
        return SITE_SAVE_ERROR;

    // Buka file dalam mode append
    File file = SD.open(SD_SITES_CSV_PATH, FILE_APPEND);

    if (!file)
        return SITE_SAVE_ERROR;

    // Jika file sudah memiliki isi, tambahkan baris baru
    // Jika kosong, tulis header CSV terlebih dahulu
    if (file.size() == 0)
        file.println("SITE_ADDRESS");

    bool writeOK = file.println(newSite) > 0;

    file.flush();
    file.close();

    if (!writeOK)
        return SITE_SAVE_ERROR;

    // Perbarui daftar lokasi dalam RAM
    reloadSitesFromSD();

    return SITE_SAVE_OK;
}

// =========================================================================
// TEST LOG MANAGEMENT (FRAM + SD BACKUP)
// =========================================================================
bool deleteTestLogByIndex(uint16_t index)
{
    if (!framReady)
        return false;
    uint16_t count = getStoredLogCount();
    if (index >= count)
        return false;

    TestLog tempLog;
    for (uint16_t i = index; i < count - 1; i++)
    {
        uint16_t nextAddr = ADDR_LOGS_START + ((i + 1) * sizeof(TestLog));
        uint16_t currAddr = ADDR_LOGS_START + (i * sizeof(TestLog));
        fram.read(nextAddr, (uint8_t *)&tempLog, sizeof(TestLog));
        fram.write(currAddr, (uint8_t *)&tempLog, sizeof(TestLog));
    }

    fram.write16(ADDR_LOG_COUNT, count - 1);
    return true;
}

SaveLogResult saveNewTestLog(const String &siteAddress, uint32_t durationSec, float volumeLiters,
                             float peakPressureBar, float minimumPressureBar,
                             float averagePressureBar, uint8_t testMode)
{
    if (!framReady)
    {
        Serial.println("[Storage] FRAM not ready. Attempting reinitialization...");
        if (!initStorageManager())
        {
            Serial.println("[Storage] FRAM reinitialization failed.");
            return SAVE_FRAM_NOT_READY;
        }
    }

    SaveLogResult result = SAVE_OK;
    uint16_t count = getStoredLogCount();

    if (count >= MAX_STORED_LOGS)
    {
        int16_t oldestSyncedIndex = -1;
        TestLog scanLog;

        for (uint16_t i = 0; i < count; i++)
        {
            if (readTestLogByIndex(i, scanLog) && scanLog.syncStatus == 'S')
            {
                oldestSyncedIndex = i;
                break;
            }
        }

        if (oldestSyncedIndex >= 0)
        {
            deleteTestLogByIndex((uint16_t)oldestSyncedIndex);
            result = SAVE_OVERWROTE_SYNCED;
        }
        else
        {
            deleteTestLogByIndex(0);
            result = SAVE_OVERWROTE_PENDING;
        }
        count = getStoredLogCount();
    }

    uint32_t nextId = fram.read32(ADDR_NEXT_LOG_ID);
    if (nextId == 0 || nextId == 0xFFFFFFFF)
    {
        nextId = 1;
        fram.write32(ADDR_NEXT_LOG_ID, nextId);
        Serial.println("[Storage] Repaired invalid Next Log ID.");
    }

    TestLog newLog;
    newLog.logId = nextId;
    newLog.durationSec = durationSec;
    newLog.totalVolumeLiters = volumeLiters;
    newLog.peakPressureBar = peakPressureBar;
    newLog.minimumPressureBar = minimumPressureBar;
    newLog.averagePressureBar = averagePressureBar;
    newLog.testMode = testMode;
    newLog.syncStatus = 'P';
    memset(newLog.siteAddress, 0, sizeof(newLog.siteAddress));
    strncpy(newLog.siteAddress, siteAddress.c_str(), sizeof(newLog.siteAddress) - 1);
    newLog.reserved[0] = 0;
    newLog.reserved[1] = 0;

    uint16_t writeAddr = ADDR_LOGS_START + (count * sizeof(TestLog));
    bool writeVerified = false;
    TestLog writtenLog;
    uint16_t writtenCount = 0;
    uint32_t writtenNextId = 0;

    for (uint8_t retry = 0; retry < 3; retry++)
    {
        uint8_t countBytes[2];
        countBytes[0] = (uint8_t)((count + 1) & 0xFF);
        countBytes[1] = (uint8_t)(((count + 1) >> 8) & 0xFF);

        uint8_t nextIdBytes[4];
        uint32_t nextIdValue = nextId + 1;
        memcpy(nextIdBytes, &nextIdValue, sizeof(nextIdBytes));

        bool structWritten = writeFramBytes(writeAddr, (uint8_t *)&newLog, sizeof(TestLog));
        bool countWritten = writeFramBytes(ADDR_LOG_COUNT, countBytes, sizeof(countBytes));
        bool nextIdWritten = writeFramBytes(ADDR_NEXT_LOG_ID, nextIdBytes, sizeof(nextIdBytes));
        delay(5);

        bool structRead = readFramBytes(writeAddr, (uint8_t *)&writtenLog, sizeof(TestLog));
        uint8_t countReadBytes[2] = {0, 0};
        uint8_t nextIdReadBytes[4] = {0, 0, 0, 0};
        bool countRead = readFramBytes(ADDR_LOG_COUNT, countReadBytes, sizeof(countReadBytes));
        bool nextIdRead = readFramBytes(ADDR_NEXT_LOG_ID, nextIdReadBytes, sizeof(nextIdReadBytes));

        writtenCount = (uint16_t)countReadBytes[0] | ((uint16_t)countReadBytes[1] << 8);
        memcpy(&writtenNextId, nextIdReadBytes, sizeof(writtenNextId));

        if (structWritten && countWritten && nextIdWritten &&
            structRead && countRead && nextIdRead &&
            writtenCount == count + 1 &&
            writtenNextId == nextId + 1 &&
            memcmp(&newLog, &writtenLog, sizeof(TestLog)) == 0)
        {
            writeVerified = true;
            break;
        }

        Serial.print("[Storage] FRAM write retry ");
        Serial.print(retry + 1);
        Serial.println("/3");
    }

    if (!writeVerified)
    {
        Serial.println("[Storage] ERROR: FRAM write/read-back verification failed.");
        Serial.print("[Storage] Count=");
        Serial.print(writtenCount);
        Serial.print(" NextID=");
        Serial.println(writtenNextId);
        Serial.print("[Storage] Struct match=");
        Serial.println(memcmp(&newLog, &writtenLog, sizeof(TestLog)) == 0 ? "YES" : "NO");

        if (sdReady)
        {
            appendLogToSDBackup(newLog);
            Serial.println("[Storage] Test saved to SD backup after FRAM failure.");
            return SAVE_SD_BACKUP_OK;
        }
        return SAVE_FRAM_VERIFY_ERROR;
    }

    // Also append a permanent backup copy to the microSD card if present
    appendLogToSDBackup(newLog);

    Serial.print("[Storage] Saved Test Log #");
    Serial.print(nextId);
    Serial.print(" at Site: ");
    Serial.println(newLog.siteAddress);
    return result;
}

bool readTestLogByIndex(uint16_t index, TestLog &outLog)
{
    if (!framReady)
        return false;
    uint16_t count = getStoredLogCount();
    if (index >= count)
        return false;

    uint16_t readAddr = ADDR_LOGS_START + (index * sizeof(TestLog));
    fram.read(readAddr, (uint8_t *)&outLog, sizeof(TestLog));
    return true;
}


uint16_t getSDLogCount()
{
    if (!sdReady || !SD.exists("/logs/audit_backup.csv"))
        return 0;

    File file = SD.open("/logs/audit_backup.csv", FILE_READ);
    if (!file)
        return 0;

    uint16_t count = 0;

    // Lewati header CSV
    if (file.available())
        file.readStringUntil('\n');

    while (file.available())
    {
        String line = file.readStringUntil('\n');
        line.trim();

        if (line.length() > 0)
            count++;
    }

    file.close();
    return count;
}

bool readSDLogByIndex(uint16_t index, TestLog &outLog)
{
    if (!sdReady || !SD.exists("/logs/audit_backup.csv"))
        return false;

    File file = SD.open("/logs/audit_backup.csv", FILE_READ);
    if (!file)
        return false;

    // Lewati header
    if (file.available())
        file.readStringUntil('\n');

    uint16_t currentIndex = 0;
    bool found = false;

    while (file.available())
    {
        String line = file.readStringUntil('\n');
        line.trim();

        if (line.length() == 0)
            continue;

        if (currentIndex == index)
        {
            int p1 = line.indexOf(',');
            int p2 = line.indexOf(',', p1 + 1);
            int p3 = line.indexOf(',', p2 + 1);
            int p4 = line.indexOf(',', p3 + 1);
            int p5 = line.indexOf(',', p4 + 1);
            int p6 = line.indexOf(',', p5 + 1);
            int p7 = line.indexOf(',', p6 + 1);

            if (p1 < 0 || p2 < 0 || p3 < 0 ||
                p4 < 0 || p5 < 0 || p6 < 0)
                break;

            outLog.logId = line.substring(0, p1).toInt();

            String site = line.substring(p1 + 1, p2);
            memset(outLog.siteAddress, 0, sizeof(outLog.siteAddress));
            strncpy(outLog.siteAddress, site.c_str(),
                    sizeof(outLog.siteAddress) - 1);

            String mode = line.substring(p2 + 1, p3);
            outLog.testMode = (mode == "FULL") ? 0 :
                              (mode == "PRES") ? 1 : 2;

            String duration = line.substring(p3 + 1, p4);
            duration.replace("s", "");
            outLog.durationSec = duration.toInt();

            String volume = line.substring(p4 + 1, p5);
            volume.replace("L", "");
            outLog.totalVolumeLiters = volume.toFloat();

            if (p7 >= 0)
            {
                String minimum = line.substring(p5 + 1, p6);
                minimum.replace("Bar", "");
                outLog.minimumPressureBar = minimum.toFloat();

                String average = line.substring(p6 + 1, p7);
                average.replace("Bar", "");
                outLog.averagePressureBar = average.toFloat();

                int p8 = line.indexOf(',', p7 + 1);
                if (p8 >= 0)
                {
                    String peak = line.substring(p7 + 1, p8);
                    peak.replace("Bar", "");
                    outLog.peakPressureBar = peak.toFloat();

                    String status = line.substring(p8 + 1);
                    outLog.syncStatus = status.length() > 0 ? status.charAt(0) : 'P';
                }
                else
                {
                    outLog.peakPressureBar = outLog.averagePressureBar;
                }
            }
            else
            {
                String pressure = line.substring(p5 + 1, p6);
                pressure.replace("Bar", "");
                outLog.peakPressureBar = pressure.toFloat();
                outLog.minimumPressureBar = outLog.peakPressureBar;
                outLog.averagePressureBar = outLog.peakPressureBar;

                String status = line.substring(p6 + 1);
                outLog.syncStatus = status.length() > 0 ? status.charAt(0) : 'P';
            }

            outLog.reserved[0] = 0;
            outLog.reserved[1] = 0;

            found = true;
            break;
        }

        currentIndex++;
    }

    file.close();
    return found;
}


void markLogAsSynced(uint16_t index)
{
    TestLog log;
    if (readTestLogByIndex(index, log))
    {
        log.syncStatus = 'S';
        uint16_t writeAddr = ADDR_LOGS_START + (index * sizeof(TestLog));
        fram.write(writeAddr, (uint8_t *)&log, sizeof(TestLog));
    }
}

void clearAllStoredLogs()
{
    if (!framReady)
        return;
    fram.write16(ADDR_LOG_COUNT, 0);
    Serial.println("[Storage] All stored logs cleared.");
}
uint16_t getStoredLogCount()
{
    if (!framReady)
        return 0;
    uint16_t count = fram.read16(ADDR_LOG_COUNT);
    return (count > MAX_STORED_LOGS) ? MAX_STORED_LOGS : count;
}
uint16_t getFreeLogSlots()
{
    uint16_t used = getStoredLogCount();
    return (used >= MAX_STORED_LOGS) ? 0 : (MAX_STORED_LOGS - used);
}
uint8_t getStorageUsagePercent()
{
    uint16_t used = getStoredLogCount();
    return (uint8_t)((used * 100UL) / MAX_STORED_LOGS);
}
uint16_t getPendingSyncCount()
{
    if (!framReady)
        return 0;
    uint16_t count = getStoredLogCount();
    uint16_t pending = 0;
    TestLog tempLog;
    for (uint16_t i = 0; i < count; i++)
    {
        if (readTestLogByIndex(i, tempLog) && tempLog.syncStatus == 'P')
        {
            pending++;
        }
    }
    return pending;
}
String formatLogAsCSV(const TestLog &log)
{
    String modeStr = (log.testMode == 0) ? "FULL" : (log.testMode == 1 ? "PRES" : "VOL");
    String csv = String(log.logId) + ",";
    csv += String(log.siteAddress) + ",";
    csv += modeStr + ",";
    csv += String(log.durationSec) + "s,";
    csv += String(log.totalVolumeLiters, 3) + "L,";
    csv += String(log.minimumPressureBar, 3) + "Bar,";
    csv += String(log.averagePressureBar, 3) + "Bar,";
    csv += String(log.peakPressureBar, 3) + "Bar,";
    csv += String(log.syncStatus);
    return csv;
}