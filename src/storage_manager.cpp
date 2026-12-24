#include "storage_manager.h"
#include "config.h"
#include <Wire.h>
#include <SPI.h>
#include <SD.h>
#include <FRAM.h>
#include <RTClib.h>
#include <math.h>

static FRAM fram;
static RTC_DS3231 clockRtc;
static bool framReady = false;
static bool sdReady = false;
static bool clockReady = false;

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
// 0x0100 onwards  : Legacy-compatible log records (44 bytes * 15 = 660 bytes)
// 0x0400 onwards  : Min/average pressure metrics keyed by each record's log ID
// 0x0500 onwards  : Test start timestamps keyed by each record's log ID
// =========================================================================
#define ADDR_MAGIC_HEADER 0x0000
#define ADDR_FLOW_K_FACTOR 0x0004
#define ADDR_PRESSURE_OFFSET 0x0008
#define ADDR_LOG_COUNT 0x000C
#define ADDR_NEXT_LOG_ID 0x0010
#define ADDR_MAX_PRESSURE_BAR 0x0014
#define ADDR_LOGS_START 0x0100
#define ADDR_LOG_PRESSURE_STATS_START 0x0400
#define ADDR_LOG_TIMESTAMP_START 0x0500

#define FRAM_MAGIC_VALUE 0x57415452UL

struct StoredTestLog
{
    uint32_t logId;
    uint32_t durationSec;
    float totalVolumeLiters;
    float peakPressureBar;
    uint8_t testMode;
    char syncStatus;
    char siteAddress[24];
    uint8_t reserved[2];
};

struct StoredPressureStats
{
    uint32_t logId;
    float minPressureBar;
    float averagePressureBar;
};

struct StoredTestTimestamp
{
    uint32_t logId;
    char timestamp[20];
};

static_assert(sizeof(StoredTestLog) == 44, "Stored FRAM log layout must remain 44 bytes");
static_assert(sizeof(StoredPressureStats) == 12, "Stored pressure stats layout must remain 12 bytes");
static_assert(sizeof(StoredTestTimestamp) == 24, "Stored timestamp layout must remain 24 bytes");

static uint16_t getLogAddress(uint16_t index)
{
    return ADDR_LOGS_START + (index * sizeof(StoredTestLog));
}

static uint16_t getPressureStatsAddress(uint16_t index)
{
    return ADDR_LOG_PRESSURE_STATS_START + (index * sizeof(StoredPressureStats));
}

static uint16_t getTestTimestampAddress(uint16_t index)
{
    return ADDR_LOG_TIMESTAMP_START + (index * sizeof(StoredTestTimestamp));
}

static void writeTestLogRecord(uint16_t index, const TestLog &log)
{
    StoredTestLog storedLog;
    storedLog.logId = log.logId;
    storedLog.durationSec = log.durationSec;
    storedLog.totalVolumeLiters = log.totalVolumeLiters;
    storedLog.peakPressureBar = log.peakPressureBar;
    storedLog.testMode = log.testMode;
    storedLog.syncStatus = log.syncStatus;
    memcpy(storedLog.siteAddress, log.siteAddress, sizeof(storedLog.siteAddress));
    memcpy(storedLog.reserved, log.reserved, sizeof(storedLog.reserved));
    fram.write(getLogAddress(index), (uint8_t *)&storedLog, sizeof(storedLog));

    StoredPressureStats stats = {
        log.logId,
        log.minPressureBar,
        log.averagePressureBar
    };
    fram.write(getPressureStatsAddress(index), (uint8_t *)&stats, sizeof(stats));

    StoredTestTimestamp timestamp;
    timestamp.logId = log.logId;
    memset(timestamp.timestamp, 0, sizeof(timestamp.timestamp));
    strncpy(timestamp.timestamp, log.timestamp, sizeof(timestamp.timestamp) - 1);
    fram.write(getTestTimestampAddress(index), (uint8_t *)&timestamp, sizeof(timestamp));
}

static void readTestLogRecord(uint16_t index, TestLog &log)
{
    StoredTestLog storedLog;
    fram.read(getLogAddress(index), (uint8_t *)&storedLog, sizeof(storedLog));

    log.logId = storedLog.logId;
    log.durationSec = storedLog.durationSec;
    log.totalVolumeLiters = storedLog.totalVolumeLiters;
    log.peakPressureBar = storedLog.peakPressureBar;
    log.testMode = storedLog.testMode;
    log.syncStatus = storedLog.syncStatus;
    memcpy(log.siteAddress, storedLog.siteAddress, sizeof(log.siteAddress));
    memcpy(log.reserved, storedLog.reserved, sizeof(log.reserved));
    log.minPressureBar = NAN;
    log.averagePressureBar = NAN;
    memset(log.timestamp, 0, sizeof(log.timestamp));

    StoredPressureStats stats;
    fram.read(getPressureStatsAddress(index), (uint8_t *)&stats, sizeof(stats));
    if (stats.logId == log.logId &&
        isfinite(stats.minPressureBar) &&
        isfinite(stats.averagePressureBar) &&
        stats.minPressureBar >= 0.0f &&
        stats.minPressureBar <= log.peakPressureBar &&
        stats.averagePressureBar >= stats.minPressureBar &&
        stats.averagePressureBar <= log.peakPressureBar)
    {
        log.minPressureBar = stats.minPressureBar;
        log.averagePressureBar = stats.averagePressureBar;
    }

    StoredTestTimestamp timestamp;
    fram.read(getTestTimestampAddress(index), (uint8_t *)&timestamp, sizeof(timestamp));
    if (timestamp.logId == log.logId)
    {
        memcpy(log.timestamp, timestamp.timestamp, sizeof(log.timestamp));
        log.timestamp[sizeof(log.timestamp) - 1] = '\0';
    }
}

static bool ensureLogCsvSchema()
{
    const char *logPath = "/logs/audit_backup.csv";
    const char *tempPath = "/logs/audit_backup.tmp";
    const char *backupPath = "/logs/audit_backup.migrate.bak";
    const char *header = "ID,SITE_ADDRESS,MODE,DURATION,VOLUME,PEAK_PRESSURE,STATUS,MIN_PRESSURE_BAR,AVERAGE_PRESSURE_BAR,TEST_TIMESTAMP";

    if (SD.exists(backupPath))
    {
        if (SD.exists(logPath))
        {
            SD.remove(backupPath);
        }
        else if (!SD.rename(backupPath, logPath))
        {
            Serial.println("[Storage] ERROR: Could not restore the SD log backup.");
            return false;
        }
    }

    if (!SD.exists(logPath))
        return true;

    File source = SD.open(logPath, FILE_READ);
    if (!source)
    {
        Serial.println("[Storage] ERROR: Could not read the SD log for schema update.");
        return false;
    }

    String oldHeader = source.readStringUntil('\n');
    bool hasPressureMetrics = oldHeader.indexOf("MIN_PRESSURE_BAR") >= 0 &&
                              oldHeader.indexOf("AVERAGE_PRESSURE_BAR") >= 0;
    bool hasTimestamp = oldHeader.indexOf("TEST_TIMESTAMP") >= 0;
    if (hasPressureMetrics && hasTimestamp)
    {
        source.close();
        return true;
    }

    if (SD.exists(tempPath))
        SD.remove(tempPath);

    File temp = SD.open(tempPath, FILE_WRITE);
    if (!temp)
    {
        source.close();
        Serial.println("[Storage] ERROR: Could not create the updated SD log.");
        return false;
    }

    bool copyOK = temp.println(header) > 0;
    while (source.available())
    {
        String line = source.readStringUntil('\n');
        line.trim();
        if (line.length() == 0)
            continue;

        if (!hasPressureMetrics)
            line += ",,";
        if (!hasTimestamp)
            line += ",";
        if (temp.println(line) == 0)
            copyOK = false;
    }

    source.close();
    temp.flush();
    temp.close();

    if (!copyOK)
    {
        SD.remove(tempPath);
        Serial.println("[Storage] ERROR: Failed while updating the SD log.");
        return false;
    }

    if (!SD.rename(logPath, backupPath))
    {
        SD.remove(tempPath);
        Serial.println("[Storage] ERROR: Could not preserve the original SD log.");
        return false;
    }

    if (!SD.rename(tempPath, logPath))
    {
        SD.rename(backupPath, logPath);
        Serial.println("[Storage] ERROR: Could not install the updated SD log.");
        return false;
    }

    SD.remove(backupPath);
    return true;
}

static bool appendLogToSDBackup(const TestLog &log)
{
    if (!sdReady)
        return true;

    if (!SD.exists("/logs"))
    {
        SD.mkdir("/logs");
    }

    if (!ensureLogCsvSchema())
        return false;

    bool writeHeader = !SD.exists("/logs/audit_backup.csv");
    File f = SD.open("/logs/audit_backup.csv", FILE_APPEND);
    if (!f)
    {
        Serial.println("[Storage] ERROR: Could not append the test log to SD.");
        return false;
    }

    if (writeHeader)
    {
        if (f.println("ID,SITE_ADDRESS,MODE,DURATION,VOLUME,PEAK_PRESSURE,STATUS,MIN_PRESSURE_BAR,AVERAGE_PRESSURE_BAR,TEST_TIMESTAMP") == 0)
        {
            f.close();
            Serial.println("[Storage] ERROR: Failed writing the SD log header.");
            return false;
        }
    }
    bool writeOK = f.println(formatLogAsCSV(log)) > 0;
    f.close();
    if (!writeOK)
    {
        Serial.println("[Storage] ERROR: Failed writing the test log to SD.");
        return false;
    }
    return true;
}

bool initStorageManager()
{
    // 1. Mount MB85RC256V FRAM over I2C
    uint8_t framAddress = 0;
    for (uint8_t address = 0x50; address <= 0x57; address++)
    {
        if (fram.begin(address) == FRAM_OK)
        {
            framAddress = address;
            break;
        }
    }

    if (framAddress == 0)
    {
        Serial.println("[Storage] ERROR: MB85RC256V FRAM not found at 0x50-0x57. Check I2C wiring, power, and A0-A2 address pins.");
        framReady = false;
    }
    else
    {
        framReady = true;
        Serial.print("[Storage] MB85RC256V FRAM detected at 0x");
        Serial.println(framAddress, HEX);
        uint32_t magic = fram.read32(ADDR_MAGIC_HEADER);
        if (magic != FRAM_MAGIC_VALUE)
        {
            Serial.println("[Storage] Blank FRAM detected. Formatting initial memory map...");
            fram.write32(ADDR_MAGIC_HEADER, FRAM_MAGIC_VALUE);
            saveCalibrationToFRAM(DEFAULT_FLOW_K_FACTOR, DEFAULT_PRESSURE_OFFSET, DEFAULT_MAX_PRESSURE_BAR);
            fram.write16(ADDR_LOG_COUNT, 0);
            fram.write32(ADDR_NEXT_LOG_ID, 1);
        }
        else
        {
            Serial.println("[Storage] FRAM mounted successfully.");
        }
    }

    if (!clockRtc.begin())
    {
        Serial.println("[Storage] WARNING: DS3231 RTC not found; test timestamps unavailable.");
        clockReady = false;
    }
    else if (clockRtc.lostPower())
    {
        Serial.println("[Storage] WARNING: DS3231 lost power; set its clock before recording timestamps.");
        clockReady = false;
    }
    else
    {
        clockReady = true;
        Serial.println("[Storage] DS3231 RTC ready (local WIB time).");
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

bool getCurrentTimestamp(char *buffer, size_t bufferSize)
{
    if (buffer == NULL || bufferSize == 0)
        return false;

    buffer[0] = '\0';
    if (!clockReady || bufferSize < 20)
        return false;

    DateTime now = clockRtc.now();
    int written = snprintf(
        buffer,
        bufferSize,
        "%04d-%02d-%02d %02d:%02d:%02d",
        now.year(),
        now.month(),
        now.day(),
        now.hour(),
        now.minute(),
        now.second());
    return written > 0 && (size_t)written < bufferSize;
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

    for (uint16_t i = index; i < count - 1; i++)
    {
        TestLog nextLog;
        if (!readTestLogByIndex(i + 1, nextLog))
            return false;
        writeTestLogRecord(i, nextLog);
    }

    fram.write16(ADDR_LOG_COUNT, count - 1);
    return true;
}

SaveLogResult saveNewTestLog(const String &siteAddress, uint32_t durationSec, float volumeLiters, const PressureStats &pressureStats, const char *timestamp, uint8_t testMode)
{
    if (!framReady)
        return SAVE_ERROR;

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

    TestLog newLog;
    newLog.logId = nextId;
    newLog.durationSec = durationSec;
    newLog.totalVolumeLiters = volumeLiters;
    newLog.peakPressureBar = pressureStats.maxPressureBar;
    newLog.testMode = testMode;
    newLog.syncStatus = 'P';
    memset(newLog.siteAddress, 0, sizeof(newLog.siteAddress));
    strncpy(newLog.siteAddress, siteAddress.c_str(), sizeof(newLog.siteAddress) - 1);
    newLog.reserved[0] = 0;
    newLog.reserved[1] = 0;
    newLog.minPressureBar = pressureStats.minPressureBar;
    newLog.averagePressureBar = pressureStats.averagePressureBar;
    memset(newLog.timestamp, 0, sizeof(newLog.timestamp));
    if (timestamp != NULL)
        strncpy(newLog.timestamp, timestamp, sizeof(newLog.timestamp) - 1);

    writeTestLogRecord(count, newLog);

    fram.write16(ADDR_LOG_COUNT, count + 1);
    fram.write32(ADDR_NEXT_LOG_ID, nextId + 1);

    // Also append a permanent backup copy to the microSD card if present
    bool sdBackupSaved = appendLogToSDBackup(newLog);

    Serial.print("[Storage] Saved Test Log #");
    Serial.print(nextId);
    Serial.print(" at Site: ");
    Serial.println(newLog.siteAddress);
    return sdBackupSaved ? result : SAVE_SD_BACKUP_ERROR;
}

bool readTestLogByIndex(uint16_t index, TestLog &outLog)
{
    if (!framReady)
        return false;
    uint16_t count = getStoredLogCount();
    if (index >= count)
        return false;

    readTestLogRecord(index, outLog);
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
            int p8 = (p7 >= 0) ? line.indexOf(',', p7 + 1) : -1;
            int p9 = (p8 >= 0) ? line.indexOf(',', p8 + 1) : -1;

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

            String pressure = line.substring(p5 + 1, p6);
            pressure.replace("Bar", "");
            outLog.peakPressureBar = pressure.toFloat();

            String status = (p7 >= 0)
                ? line.substring(p6 + 1, p7)
                : line.substring(p6 + 1);
            outLog.syncStatus = status.length() > 0 ?
                                status.charAt(0) : 'P';

            outLog.minPressureBar = NAN;
            outLog.averagePressureBar = NAN;
            if (p7 >= 0)
            {
                String minPressure = (p8 >= 0)
                    ? line.substring(p7 + 1, p8)
                    : line.substring(p7 + 1);
                minPressure.replace("Bar", "");
                if (minPressure.length() > 0)
                    outLog.minPressureBar = minPressure.toFloat();

                if (p8 >= 0)
                {
                    String averagePressure = (p9 >= 0)
                        ? line.substring(p8 + 1, p9)
                        : line.substring(p8 + 1);
                    averagePressure.replace("Bar", "");
                    if (averagePressure.length() > 0)
                        outLog.averagePressureBar = averagePressure.toFloat();
                }
            }

            memset(outLog.timestamp, 0, sizeof(outLog.timestamp));
            if (p9 >= 0)
            {
                String timestamp = line.substring(p9 + 1);
                strncpy(outLog.timestamp, timestamp.c_str(), sizeof(outLog.timestamp) - 1);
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
        writeTestLogRecord(index, log);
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
    csv += String(log.peakPressureBar, 3) + "Bar,";
    csv += String(log.syncStatus) + ",";
    if (isfinite(log.minPressureBar))
        csv += String(log.minPressureBar, 3);
    csv += ",";
    if (isfinite(log.averagePressureBar))
        csv += String(log.averagePressureBar, 3);
    csv += ",";
    csv += log.timestamp;
    return csv;
}