/**
 * Project DSP-DFT — Firebase Realtime Database -> Google Sheets Sync
 *
 * Trigger Configuration (Apps Script -> Triggers):
 *   - Function: syncFirebaseToSheets
 *   - Deployment: Head
 *   - Event source: Time-driven
 *   - Type: Minutes timer -> Every 15 minutes
 *   - Failure notification: Notify me daily
 *
 * Export each tab via File -> Download -> Comma Separated Values (.csv)
 * into:
 *   data/raw/room1.csv
 *   data/raw/room2.csv
 *   data/raw/room3.csv
 */

// --- USER CONFIG ---
const FIREBASE_URL = "YOUR_FIREBASE_RTDB_URL"; // Without trailing slash
// Leave empty ("") if using Test Mode; paste your Database Secret if using Locked Mode
const FIREBASE_AUTH = "";

// Maps Firebase paths to Google Sheet tab names
const ROOMS = [
  { path: "room_1", sheetName: "Room1" },
  { path: "room_2", sheetName: "Room2" },
  { path: "room_3", sheetName: "Room3" }
];

function syncFirebaseToSheets() {
  const ss = SpreadsheetApp.getActiveSpreadsheet();
  const baseUrl = FIREBASE_URL.trim().replace(/\/+$/, "");

  ROOMS.forEach(room => {
    let url = `${baseUrl}/${room.path}.json`;
    if (FIREBASE_AUTH) {
      url += `?auth=${FIREBASE_AUTH}`;
    }

    const response = UrlFetchApp.fetch(url, { muteHttpExceptions: true });
    if (response.getResponseCode() !== 200) {
      Logger.log(`Error fetching ${room.path}: HTTP ${response.getResponseCode()}`);
      return;
    }

    const data = JSON.parse(response.getContentText());
    if (!data || typeof data !== "object") {
      Logger.log(`No data yet for ${room.path}`);
      return;
    }

    // Get or create the room's tab
    let sheet = ss.getSheetByName(room.sheetName);
    if (!sheet) {
      sheet = ss.insertSheet(room.sheetName);
    }

    // Convert Firebase JSON object into rows (compatible with both /<epoch> and push keys)
    const rows = Object.keys(data)
      .map(key => data[key])
      .filter(entry => entry && typeof entry === "object")
      .map(entry => {
        const humidity =
          entry.humidity !== null &&
          entry.humidity !== undefined &&
          entry.humidity !== "" &&
          Number.isFinite(Number(entry.humidity))
            ? Number(entry.humidity)
            : "";
        const temp =
          entry.temp !== null &&
          entry.temp !== undefined &&
          entry.temp !== "" &&
          Number.isFinite(Number(entry.temp))
            ? Number(entry.temp)
            : "";

        return [
          entry.date ? String(entry.date).trim() : "",
          entry.time ? String(entry.time).trim() : "",
          humidity,
          temp
        ];
      });

    // Sort chronologically by date then time
    rows.sort((a, b) => `${a[0]} ${a[1]}`.localeCompare(`${b[0]} ${b[1]}`));

    // Clear old data and write fresh headers + rows
    sheet.clearContents();
    sheet.getRange(1, 1, 1, 4).setValues([["date", "time", "humidity", "temp"]]);
    sheet.setFrozenRows(1);

    if (rows.length > 0) {
      // Force date & time columns to plain text BEFORE writing so Sheets doesn't reformat them
      sheet.getRange(2, 1, rows.length, 2).setNumberFormat("@");
      sheet.getRange(2, 3, rows.length, 2).setNumberFormat("0.0");
      sheet.getRange(2, 1, rows.length, 4).setValues(rows);
    }
  });
}
