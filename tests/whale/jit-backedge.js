/* A loop head is typed from its entry edge, so the body is emitted reading each
   local in the domain that edge gave it. A back edge that changes the domain
   (`s` is a number at the head, the body parks a value there) used to make the
   generator refuse the whole function - the emitted body would have read the
   wrong half of the slot.

   It now converts on the edge instead: a parked value that is a number goes
   back into the double, and one that is not deopts - the frame is interpreted
   and the answer is still right. Both halves are asserted here, because the
   second one is the case a cast would have got wrong. */

function eq(what, got, want)
{
    if (got !== want) {
        console.log("FAIL: " + what + ": got " + got + ", want " + want);
        throw new Error("mismatch: " + what);
    }
}

/* The numeric half: the element comes back as a parked value, the sum goes
   back into the double the head reads. */
function sumGrid(g, rows, cols)
{
    var s = 0;
    for (var r = 0; r < rows; r++)
        for (var c = 0; c < cols; c++)
            s += g[r][c];
    return s;
}

var grid = [];
for (var i = 0; i < 8; i++) {
    var row = [];
    for (var j = 0; j < 8; j++) row[j] = i * 8 + j;
    grid[i] = row;
}
eq("sumGrid", sumGrid(grid, 8, 8), 2016);

/* The deopt half: the same shape, but the element is a string, so the parked
   value is not a number and the edge guard has to deopt rather than read a
   double out of it. */
function concatGrid(g, rows, cols)
{
    var s = 0;
    for (var r = 0; r < rows; r++)
        for (var c = 0; c < cols; c++)
            s += g[r][c];
    return s;
}

var sgrid = [];
for (var i = 0; i < 4; i++) {
    var row = [];
    for (var j = 0; j < 4; j++) row[j] = "x";
    sgrid[i] = row;
}
eq("concatGrid", concatGrid(sgrid, 4, 4), "0xxxxxxxxxxxxxxxx");


console.log("jit-backedge ok");
