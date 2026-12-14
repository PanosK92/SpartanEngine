// The first column identifies a test case (car, axle, load, ...).
// All remaining columns in these validation tables are numeric.
export function parse_csv(csv, allowEmpty = false) {
  const records = []; let row = [], field = "", quoted = false;
  for (let i = 0; i < csv.length; ++i) {
    const c = csv[i];
    if (c === '"') {
      if (quoted && csv[i + 1] === '"') { field += '"'; ++i; }
      else quoted = !quoted;
    } else if (!quoted && (c === "," || c === "\n")) {
      row.push(field.replace(/\r$/, "")); field = "";
      if (c === "\n") { records.push(row); row = []; }
    } else field += c;
  }
  if (quoted) throw new Error("Unterminated CSV field");
  if (field || row.length) { row.push(field.replace(/\r$/, "")); records.push(row); }
  const [keys, ...rows] = records;
  if (!keys || (!allowEmpty && !rows.length)) throw new Error("Empty vehicle summary");
  if (keys.some(key => !key.trim()) || new Set(keys).size !== keys.length)
    throw new Error("Invalid or duplicate CSV column name");
  return rows.map(values => {
    if (values.length !== keys.length) throw new Error("Invalid vehicle summary row");
    return Object.fromEntries(values.map((value, i) => {
      if (i && (!value.trim() || !Number.isFinite(Number(value)))) throw new Error("Non-finite vehicle measurement");
      return [keys[i], i === 0 ? value : Number(value)];
    }));
  });
}
