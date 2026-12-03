struct Runner {
    void execute();
    void invoke() { execute(); }
};

Runner make_runner();

struct CallerA {
    Runner objectA;
    void drive_a() { objectA.execute(); }
};

struct CallerB {
    Runner objectB;
    void drive_b() { objectB.execute(); }
};

void drive_expression() {
    make_runner().execute();
}

void execute_extra();

void drive_extra() {
    execute_extra();
}

void overloaded(int) {}
void overloaded(int, int) {}
void drive_overloaded() {
    overloaded(1);
}

void same_arity(int) {}
void same_arity(double) {}
void drive_same_arity() {
    same_arity(1);
}