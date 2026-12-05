// IEEE 1800-2023 §12.7.3 (multidimensional & sparse procedural foreach)
// and §18.5.8.1 (multidimensional & sparse foreach in class constraints).
class multidim_crv_c;
  rand int grid[2][3];
  rand int cube[2][2][2];

  constraint c_2d {
    foreach (grid[i, j]) {
      grid[i][j] inside {[0:15]};
    }
  }

  constraint c_sparse {
    foreach (grid[, j]) {
      grid[0][j] >= j;
    }
    foreach (cube[i, , k]) {
      cube[i][0][k] < 8;
    }
  }

  constraint c_this_member {
    foreach (this.grid[r, c]) {
      this.grid[r][c] >= 0;
    }
  }
endclass

module foreach_multidim_and_constraints (
  input  logic [3:0] mat [0:1][0:2],
  output logic [7:0] sum_all,
  output logic [7:0] sum_row0
);
  typedef struct {
    int vals[2][2];
  } box_t;

  box_t          boxes[2];
  int            cube3d[2][2][2];
  multidim_crv_c obj;

  always_comb begin
    sum_all = 8'd0;
    foreach (mat[i, j]) begin
      sum_all = sum_all + {4'd0, mat[i][j]};
    end

    sum_row0 = 8'd0;
    foreach (mat[, j]) begin
      sum_row0 = sum_row0 + {4'd0, mat[0][j]};
    end
  end

  initial begin
    foreach (boxes[0].vals[i, j]) begin
      boxes[0].vals[i][j] = i + j;
    end
    foreach (cube3d[i, , k]) begin
      cube3d[i][0][k] = i + k;
    end
    obj = new();
  end
endmodule
